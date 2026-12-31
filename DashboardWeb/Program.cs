using System.Collections.Concurrent;
using System.Diagnostics;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Threading.RateLimiting;
using Microsoft.AspNetCore.HttpOverrides;
using Microsoft.Data.Sqlite;

var builder = WebApplication.CreateBuilder(args);
builder.Host.UseWindowsService(options =>
{
    options.ServiceName = "TransferUDT Dashboard";
});
builder.Logging.ClearProviders();
builder.Logging.AddConsole();
var settings = builder.Configuration.GetSection("Dashboard").Get<DashboardSettings>() ?? new DashboardSettings();
settings.Normalize();

builder.WebHost.ConfigureKestrel(options =>
{
    options.Limits.MaxRequestBodySize = settings.MaxHeartbeatBodyBytes;
    options.Limits.MaxRequestHeadersTotalSize = settings.MaxRequestHeadersBytes;
    var address = IPAddress.Parse(settings.BindAddress);
    options.Listen(address, settings.HttpsPort, listen =>
    {
        if (settings.RequireHttps)
        {
            if (string.IsNullOrWhiteSpace(settings.CertificatePath) || !File.Exists(settings.CertificatePath))
            {
                throw new InvalidOperationException($"HTTPS is required, but the certificate was not found: {settings.CertificatePath}");
            }
            var password = Environment.GetEnvironmentVariable(settings.CertificatePasswordEnv);
            if (string.IsNullOrEmpty(password))
            {
                throw new InvalidOperationException(
                    $"HTTPS is required, but certificate password environment variable '{settings.CertificatePasswordEnv}' is empty.");
            }
            listen.UseHttps(settings.CertificatePath, password);
        }
    });
});

builder.Services.AddSingleton(settings);
builder.Services.AddSingleton(TimeProvider.System);
builder.Services.AddSingleton<ISecretProvider, EnvironmentSecretProvider>();
builder.Services.AddSingleton<DashboardStore>();
builder.Services.AddSingleton<HeartbeatSignatureVerifier>();
builder.Services.AddSingleton<ServerReadModel>();
builder.Services.AddSingleton<SessionStore>();
builder.Services.AddSingleton<ObservabilityService>();
builder.Services.AddDashboardTelemetry(settings, builder.Configuration);
builder.Services.AddRateLimiter(options =>
{
    options.RejectionStatusCode = StatusCodes.Status429TooManyRequests;
    options.OnRejected = (context, _) =>
    {
        var path = context.HttpContext.Request.Path.Value ?? "";
        var policy = path.Equals("/api/login", StringComparison.OrdinalIgnoreCase) ? "login" :
            path.Equals("/api/agents/heartbeat", StringComparison.OrdinalIgnoreCase) ? "heartbeat" : "other";
        context.HttpContext.RequestServices.GetService<DashboardTelemetry>()?.RecordRateLimit(policy);
        return ValueTask.CompletedTask;
    };
    options.AddPolicy("login", context =>
        RateLimitPartition.GetFixedWindowLimiter(
            context.Connection.RemoteIpAddress?.ToString() ?? "unknown",
            _ => new FixedWindowRateLimiterOptions
            {
                PermitLimit = settings.LoginRateLimitPermitCount,
                Window = TimeSpan.FromSeconds(settings.LoginRateLimitWindowSeconds),
                QueueLimit = 0,
                AutoReplenishment = true
            }));
    options.AddPolicy("heartbeat", context =>
        RateLimitPartition.GetFixedWindowLimiter(
            context.Connection.RemoteIpAddress?.ToString() ?? "unknown",
            _ => new FixedWindowRateLimiterOptions
            {
                PermitLimit = settings.HeartbeatRateLimitPermitCount,
                Window = TimeSpan.FromSeconds(settings.HeartbeatRateLimitWindowSeconds),
                QueueLimit = 0,
                AutoReplenishment = true
            }));
});

var app = builder.Build();
app.UseForwardedHeaders(new ForwardedHeadersOptions
{
    ForwardedHeaders = ForwardedHeaders.XForwardedFor | ForwardedHeaders.XForwardedProto
});
app.Use(async (context, next) =>
{
    context.Response.Headers["X-Content-Type-Options"] = "nosniff";
    context.Response.Headers["X-Frame-Options"] = "DENY";
    context.Response.Headers["Referrer-Policy"] = "no-referrer";
    context.Response.Headers["Content-Security-Policy"] =
        "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; " +
        "img-src 'self'; connect-src 'self'; object-src 'none'; base-uri 'none'; " +
        "frame-ancestors 'none'; form-action 'self'";
    await next();
});
app.UseRateLimiter();
app.UseDefaultFiles();
app.UseStaticFiles();

var store = app.Services.GetRequiredService<DashboardStore>();
using (DashboardTelemetry.Activities.StartActivity("dashboard.database.initialize"))
{
    store.Initialize();
}

app.Use(async (context, next) =>
{
    if (settings.RequireHttps && !context.Request.IsHttps)
    {
        context.Response.StatusCode = StatusCodes.Status426UpgradeRequired;
        await context.Response.WriteAsJsonAsync(new { error = "HTTPS is required." });
        return;
    }

    var path = context.Request.Path.Value ?? "";
    var publicEndpoint = path.Equals("/api/login", StringComparison.OrdinalIgnoreCase) ||
                         path.Equals("/api/session", StringComparison.OrdinalIgnoreCase) ||
                         path.Equals("/api/agents/heartbeat", StringComparison.OrdinalIgnoreCase) ||
                         !path.StartsWith("/api/", StringComparison.OrdinalIgnoreCase);
    if (publicEndpoint)
    {
        await next();
        return;
    }

    var sessions = context.RequestServices.GetRequiredService<SessionStore>();
    if (!sessions.IsAuthenticated(context.Request.Cookies["transferudt_session"]))
    {
        context.Response.StatusCode = StatusCodes.Status401Unauthorized;
        await context.Response.WriteAsJsonAsync(new { error = "Authentication required." });
        return;
    }

    await next();
});

app.MapPost("/api/login", async (HttpContext context, SessionStore sessions, DashboardSettings cfg,
    ISecretProvider secrets, DashboardTelemetry telemetry, TimeProvider clock) =>
{
    var configuredPassword = secrets.GetSecret(cfg.OperatorPasswordEnv);
    if (string.IsNullOrWhiteSpace(configuredPassword))
    {
        telemetry.RecordLogin("misconfigured");
        return Results.Problem("Operator password environment variable is not configured.", statusCode: 503);
    }

    LoginRequest request;
    try
    {
        var body = await ReadBodyWithLimitAsync(context.Request, cfg.MaxLoginBodyBytes);
        request = JsonSerializer.Deserialize<LoginRequest>(body, JsonOptions.Default) ?? new LoginRequest();
    }
    catch (RequestBodyTooLargeException)
    {
        telemetry.RecordLogin("too_large");
        return Results.Json(new { error = "Login request is too large." },
            statusCode: StatusCodes.Status413PayloadTooLarge);
    }
    catch (JsonException)
    {
        telemetry.RecordLogin("invalid_json");
        return Results.BadRequest(new { error = "Invalid login JSON payload." });
    }
    catch (DecoderFallbackException)
    {
        telemetry.RecordLogin("invalid_utf8");
        return Results.BadRequest(new { error = "Login payload must be valid UTF-8." });
    }
    var suppliedPasswordBytes = Encoding.UTF8.GetBytes(request.Password ?? "");
    var configuredPasswordBytes = Encoding.UTF8.GetBytes(configuredPassword);
    if (suppliedPasswordBytes.Length != configuredPasswordBytes.Length ||
        !CryptographicOperations.FixedTimeEquals(suppliedPasswordBytes, configuredPasswordBytes))
    {
        telemetry.RecordLogin("invalid_credentials");
        return Results.Unauthorized();
    }

    if (!sessions.TryCreate(out var token))
    {
        telemetry.RecordLogin("capacity");
        return Results.Problem("Session capacity is temporarily exhausted.", statusCode: 503);
    }
    context.Response.Cookies.Append("transferudt_session", token, new CookieOptions
    {
        HttpOnly = true,
        Secure = cfg.RequireHttps,
        SameSite = SameSiteMode.Strict,
        Expires = clock.GetUtcNow().AddHours(cfg.SessionLifetimeHours)
    });
    telemetry.RecordLogin("success");
    return Results.Ok(new { authenticated = true });
}).RequireRateLimiting("login");

app.MapPost("/api/logout", (HttpContext context, SessionStore sessions) =>
{
    sessions.Remove(context.Request.Cookies["transferudt_session"]);
    context.Response.Cookies.Delete("transferudt_session");
    return Results.Ok(new { authenticated = false });
});

app.MapGet("/api/session", (HttpContext context, SessionStore sessions) =>
    Results.Ok(new { authenticated = sessions.IsAuthenticated(context.Request.Cookies["transferudt_session"]) }));

app.MapGet("/health/live", (TimeProvider clock) => Results.Ok(new
{
    status = "ok",
    generatedAt = clock.GetUtcNow(),
    application = "TransferUDT Dashboard"
}));

app.MapPost("/api/agents/heartbeat", async (
    HttpContext context,
    DashboardSettings cfg,
    HeartbeatSignatureVerifier verifier,
    DashboardStore dashboardStore,
    DashboardTelemetry telemetry,
    ILoggerFactory loggerFactory) =>
{
    using var activity = DashboardTelemetry.Activities.StartActivity("heartbeat.process");
    var logger = loggerFactory.CreateLogger("TransferUDT.Dashboard.Heartbeat");
    var clientId = context.Request.Headers["X-Client-Id"].ToString();
    var timestamp = context.Request.Headers["X-Timestamp"].ToString();
    var nonce = context.Request.Headers["X-Nonce"].ToString();
    var signature = context.Request.Headers["X-Signature"].ToString();
    var logClientId = BoundForLog(clientId, 128);

    string body;
    try
    {
        body = await ReadBodyWithLimitAsync(context.Request, cfg.MaxHeartbeatBodyBytes);
    }
    catch (RequestBodyTooLargeException)
    {
        telemetry.RecordHeartbeat("too_large");
        return Results.Json(new { error = "Heartbeat payload is too large." },
            statusCode: StatusCodes.Status413PayloadTooLarge);
    }
    try
    {
        if (!verifier.Verify(clientId, timestamp, nonce, signature, body, out var error))
        {
            telemetry.RecordHeartbeat("unauthorized");
            WriteDashboardLog(cfg, $"Heartbeat rejected for '{logClientId}': {error}");
            return Results.Json(new { error }, statusCode: StatusCodes.Status401Unauthorized);
        }

        var heartbeat = JsonSerializer.Deserialize<AgentHeartbeat>(body, JsonOptions.Default);
        if (heartbeat is null || !string.Equals(heartbeat.ClientId, clientId, StringComparison.Ordinal))
        {
            telemetry.RecordHeartbeat("identity_mismatch");
            return Results.BadRequest(new { error = "Heartbeat clientId must match X-Client-Id." });
        }

        var validationError = ValidateHeartbeat(heartbeat, cfg);
        if (validationError is not null)
        {
            telemetry.RecordHeartbeat("invalid_payload");
            return Results.BadRequest(new { error = validationError });
        }

        var persistenceStarted = Stopwatch.GetTimestamp();
        dashboardStore.UpsertHeartbeat(heartbeat, context.Connection.RemoteIpAddress?.ToString() ?? "");
        telemetry.RecordPersistence(Stopwatch.GetElapsedTime(persistenceStarted));
        telemetry.RecordHeartbeat("accepted");
        return Results.Ok(new { accepted = true });
    }
    catch (JsonException ex)
    {
        telemetry.RecordHeartbeat("invalid_json");
        logger.LogWarning(ex, "Invalid dashboard heartbeat payload for {ClientId}", logClientId);
        WriteDashboardLog(cfg, $"Invalid heartbeat payload for '{logClientId}'.", ex);
        return Results.BadRequest(new { error = "Invalid heartbeat JSON payload." });
    }
    catch (DecoderFallbackException ex)
    {
        telemetry.RecordHeartbeat("invalid_utf8");
        logger.LogWarning(ex, "Invalid UTF-8 dashboard heartbeat payload for {ClientId}", logClientId);
        WriteDashboardLog(cfg, $"Invalid UTF-8 heartbeat payload for '{logClientId}'.", ex);
        return Results.BadRequest(new { error = "Heartbeat payload must be valid UTF-8." });
    }
    catch (Exception ex)
    {
        telemetry.RecordHeartbeat("error");
        logger.LogError(ex, "Dashboard heartbeat failed for {ClientId}", logClientId);
        WriteDashboardLog(cfg, $"Heartbeat processing failed for '{logClientId}'.", ex);
        return Results.Problem("Dashboard heartbeat processing failed.", statusCode: StatusCodes.Status500InternalServerError);
    }
}).RequireRateLimiting("heartbeat");

app.MapGet("/api/overview", (DashboardStore dashboardStore, ServerReadModel server, DashboardSettings cfg,
    TimeProvider clock) =>
{
    var agents = dashboardStore.GetAgents(cfg.AgentOfflineAfterSeconds);
    return Results.Ok(new
    {
        generatedAt = clock.GetUtcNow(),
        agentsOnline = agents.Count(a => a.IsOnline),
        agentsOffline = agents.Count(a => !a.IsOnline),
        failedFiles = agents.Sum(a => (long)a.FailedFiles),
        pendingFiles = agents.Sum(a => (long)a.PendingFiles),
        server = server.GetStatus(),
        recentAlerts = dashboardStore.GetAlerts(cfg.AgentOfflineAfterSeconds, cfg.LowDiskWarningBytes, 20)
    });
});

app.MapGet("/api/health", (ObservabilityService observability) =>
    Results.Ok(observability.GetHealth()));

app.MapGet("/api/metrics", (int? windowHours, ObservabilityService observability) =>
    Results.Ok(observability.GetMetrics(windowHours)));

app.MapGet("/api/agents", (DashboardStore dashboardStore, DashboardSettings cfg) =>
    Results.Ok(dashboardStore.GetAgents(cfg.AgentOfflineAfterSeconds)));

app.MapGet("/api/agents/{clientId}", (string clientId, DashboardStore dashboardStore, DashboardSettings cfg) =>
{
    var agent = dashboardStore.GetAgent(clientId, cfg.AgentOfflineAfterSeconds);
    return agent is null ? Results.NotFound() : Results.Ok(agent);
});

app.MapGet("/api/transfers", (ServerReadModel server) => Results.Ok(server.GetTransfers(200)));

app.MapGet("/api/server/status", (ServerReadModel server) => Results.Ok(server.GetStatus()));

app.MapGet("/api/logs", (string? source, string? clientId, string? level, string? q, int? limit,
                         DashboardStore dashboardStore, ServerReadModel server, DashboardSettings cfg) =>
{
    var take = Math.Clamp(limit ?? 200, 1, 1000);
    var logs = new List<LogLine>();
    if (string.IsNullOrWhiteSpace(source) || source.Equals("agent", StringComparison.OrdinalIgnoreCase))
    {
        AddLogs("agent", () => dashboardStore.GetAgentLogs(clientId, level, q, take), logs, cfg);
    }
    if (string.IsNullOrWhiteSpace(source) || source.Equals("server", StringComparison.OrdinalIgnoreCase))
    {
        AddLogs("server", () => server.GetServerLogs(level, q, take), logs, cfg);
    }
    return Results.Ok(logs.OrderByDescending(l => l.Timestamp).Take(take));
});

app.Run();

static void AddLogs(string source, Func<List<LogLine>> readLogs, List<LogLine> target, DashboardSettings settings)
{
    try
    {
        target.AddRange(readLogs());
    }
    catch (Exception ex)
    {
        WriteDashboardLog(settings, $"Failed to read {source} logs.", ex);
    }
}
static void WriteDashboardLog(DashboardSettings settings, string message, Exception? exception = null)
{
    try
    {
        Directory.CreateDirectory(Path.GetDirectoryName(settings.LogPath) ?? ".");
        var line = $"[{DateTimeOffset.UtcNow:O}] {message}";
        if (exception is not null)
        {
            line += Environment.NewLine + exception;
        }
        File.AppendAllText(settings.LogPath, line + Environment.NewLine, Encoding.UTF8);
    }
    catch
    {
        // Logging must never make the HTTP endpoint fail.
    }
}

static string BoundForLog(string value, int maxLength)
{
    if (value.Length <= maxLength) return value;
    return value[..maxLength] + "...";
}

static async Task<string> ReadBodyWithLimitAsync(HttpRequest request, int maxBytes)
{
    if (request.ContentLength is > 0 && request.ContentLength > maxBytes)
    {
        throw new RequestBodyTooLargeException();
    }

    using var body = new MemoryStream(Math.Min(maxBytes, 16 * 1024));
    var buffer = new byte[8 * 1024];
    var totalBytes = 0;
    while (true)
    {
        var bytesRead = await request.Body.ReadAsync(buffer);
        if (bytesRead == 0) break;
        totalBytes = checked(totalBytes + bytesRead);
        if (totalBytes > maxBytes)
        {
            throw new RequestBodyTooLargeException();
        }
        await body.WriteAsync(buffer.AsMemory(0, bytesRead));
    }

    return new UTF8Encoding(encoderShouldEmitUTF8Identifier: false, throwOnInvalidBytes: true)
        .GetString(body.GetBuffer(), 0, totalBytes);
}

static string? ValidateHeartbeat(AgentHeartbeat heartbeat, DashboardSettings settings)
{
    static bool InvalidText(string? value, int maxLength, bool required = true) =>
        (required && string.IsNullOrWhiteSpace(value)) || (value?.Length ?? 0) > maxLength;

    if (InvalidText(heartbeat.ClientId, 128) ||
        InvalidText(heartbeat.Hostname, 255) ||
        InvalidText(heartbeat.AgentVersion, 64) ||
        InvalidText(heartbeat.ServiceStatus, 64))
    {
        return "Heartbeat identity or status fields are invalid.";
    }
    if (heartbeat.UptimeSeconds < 0 || heartbeat.PendingFiles < 0 ||
        heartbeat.ProcessedFiles < 0 || heartbeat.FailedFiles < 0 ||
        heartbeat.DiskFreeBytes < 0)
    {
        return "Heartbeat counters must not be negative.";
    }

    var arrays = new[] { heartbeat.WatchedDirs, heartbeat.RecentErrors, heartbeat.RecentLogs };
    if (arrays.Any(items => items is null || items.Length > settings.MaxHeartbeatArrayItems))
    {
        return "Heartbeat arrays exceed the configured limit.";
    }
    if (arrays.SelectMany(items => items!).Any(item =>
            InvalidText(item, settings.MaxHeartbeatStringLength, required: false)))
    {
        return "Heartbeat array entries exceed the configured limit.";
    }
    if (heartbeat.LastTransferAt is { Length: > 64 })
    {
        return "Heartbeat lastTransferAt is invalid.";
    }

    return null;
}

public partial class Program { }
