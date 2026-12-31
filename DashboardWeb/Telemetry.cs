using System.Diagnostics;
using System.Diagnostics.Metrics;
using OpenTelemetry.Exporter;
using OpenTelemetry.Metrics;
using OpenTelemetry.Resources;
using OpenTelemetry.Trace;

sealed class DashboardTelemetry
{
    public const string MeterName = "TransferUDT.Dashboard";
    public const string ActivitySourceName = "TransferUDT.Dashboard";

    public static readonly ActivitySource Activities = new(ActivitySourceName);
    private static readonly Meter Meter = new(MeterName);

    private readonly Counter<long> _loginAttempts = Meter.CreateCounter<long>(
        "transferudt.dashboard.login.attempts", description: "Dashboard login attempts.");
    private readonly Counter<long> _heartbeatRequests = Meter.CreateCounter<long>(
        "transferudt.dashboard.heartbeat.requests", description: "Signed heartbeat requests.");
    private readonly Counter<long> _rateLimitRejections = Meter.CreateCounter<long>(
        "transferudt.dashboard.ratelimit.rejections", description: "Rate-limit rejections.");
    private readonly Histogram<double> _persistenceDuration = Meter.CreateHistogram<double>(
        "transferudt.dashboard.persistence.duration", unit: "ms", description: "Heartbeat persistence duration.");

    public DashboardTelemetry(DashboardTelemetrySnapshot snapshot)
    {
        Meter.CreateObservableGauge("transferudt.dashboard.agents.online", () => snapshot.AgentsOnline);
        Meter.CreateObservableGauge("transferudt.dashboard.agents.offline", () => snapshot.AgentsOffline);
        Meter.CreateObservableGauge("transferudt.dashboard.files.pending", () => snapshot.PendingFiles);
        Meter.CreateObservableGauge("transferudt.dashboard.files.failed", () => snapshot.FailedFiles);
        Meter.CreateObservableGauge("transferudt.dashboard.disk.minimum_free_bytes", () =>
            snapshot.MinimumDiskFreeBytes >= 0
                ? new[] { new Measurement<long>(snapshot.MinimumDiskFreeBytes) }
                : Array.Empty<Measurement<long>>(), unit: "By");
        Meter.CreateObservableGauge("transferudt.dashboard.server.pending_chunks", () => snapshot.PendingChunks);
        Meter.CreateObservableGauge("transferudt.dashboard.server.failed_chunks", () => snapshot.FailedChunks);
        Meter.CreateObservableGauge("transferudt.dashboard.sessions.active", () => snapshot.ActiveSessions);
        Meter.CreateObservableGauge("transferudt.dashboard.snapshot.refresh.success", () => snapshot.RefreshSuccess);
        Meter.CreateObservableGauge("transferudt.dashboard.snapshot.refresh.last_success_unixtime", () =>
            snapshot.LastSuccessUnixTime);
        Meter.CreateObservableGauge("transferudt.dashboard.snapshot.refresh.last_success_age", () =>
            snapshot.LastSuccessAgeSeconds >= 0
                ? new[] { new Measurement<long>(snapshot.LastSuccessAgeSeconds) }
                : Array.Empty<Measurement<long>>(), unit: "s");
    }

    public void RecordLogin(string outcome) =>
        _loginAttempts.Add(1, new KeyValuePair<string, object?>("outcome", outcome));

    public void RecordHeartbeat(string outcome) =>
        _heartbeatRequests.Add(1, new KeyValuePair<string, object?>("outcome", outcome));

    public void RecordRateLimit(string policy) =>
        _rateLimitRejections.Add(1, new KeyValuePair<string, object?>("policy", policy));

    public void RecordPersistence(TimeSpan elapsed) => _persistenceDuration.Record(elapsed.TotalMilliseconds);
}

sealed class DashboardTelemetrySnapshot(TimeProvider timeProvider)
{
    private long _agentsOnline;
    private long _agentsOffline;
    private long _pendingFiles;
    private long _failedFiles;
    private long _minimumDiskFreeBytes = -1;
    private long _pendingChunks;
    private long _failedChunks;
    private long _activeSessions;
    private long _refreshSuccess;
    private long _lastSuccessUnixTime;

    public long AgentsOnline => Interlocked.Read(ref _agentsOnline);
    public long AgentsOffline => Interlocked.Read(ref _agentsOffline);
    public long PendingFiles => Interlocked.Read(ref _pendingFiles);
    public long FailedFiles => Interlocked.Read(ref _failedFiles);
    public long MinimumDiskFreeBytes => Interlocked.Read(ref _minimumDiskFreeBytes);
    public long PendingChunks => Interlocked.Read(ref _pendingChunks);
    public long FailedChunks => Interlocked.Read(ref _failedChunks);
    public long ActiveSessions => Interlocked.Read(ref _activeSessions);
    public long RefreshSuccess => Interlocked.Read(ref _refreshSuccess);
    public long LastSuccessUnixTime => Interlocked.Read(ref _lastSuccessUnixTime);
    public long LastSuccessAgeSeconds
    {
        get
        {
            var lastSuccess = LastSuccessUnixTime;
            return lastSuccess <= 0
                ? -1
                : Math.Max(0, timeProvider.GetUtcNow().ToUnixTimeSeconds() - lastSuccess);
        }
    }

    public void Update(MetricsSnapshot metrics, int activeSessions)
    {
        Interlocked.Exchange(ref _agentsOnline, metrics.AgentsOnline);
        Interlocked.Exchange(ref _agentsOffline, metrics.AgentsOffline);
        Interlocked.Exchange(ref _pendingFiles, metrics.PendingFiles);
        Interlocked.Exchange(ref _failedFiles, metrics.FailedFiles);
        Interlocked.Exchange(ref _minimumDiskFreeBytes, metrics.MinimumDiskFreeBytes);
        Interlocked.Exchange(ref _pendingChunks, metrics.Server.PendingChunks);
        Interlocked.Exchange(ref _failedChunks, metrics.Server.FailedChunks);
        Interlocked.Exchange(ref _activeSessions, activeSessions);
        Interlocked.Exchange(ref _lastSuccessUnixTime, metrics.GeneratedAt.ToUnixTimeSeconds());
        Interlocked.Exchange(ref _refreshSuccess, 1);
    }

    public void MarkRefreshFailure() => Interlocked.Exchange(ref _refreshSuccess, 0);
}

sealed class DashboardTelemetryRefreshService(
    ObservabilityService observability,
    SessionStore sessions,
    DashboardTelemetrySnapshot snapshot,
    DashboardTelemetry telemetry,
    DashboardSettings settings,
    ILogger<DashboardTelemetryRefreshService> logger) : BackgroundService
{
    protected override async Task ExecuteAsync(CancellationToken stoppingToken)
    {
        _ = telemetry; // Force instrument registration before the first request.
        using var timer = new PeriodicTimer(TimeSpan.FromSeconds(settings.TelemetryRefreshSeconds));
        do
        {
            try
            {
                snapshot.Update(observability.GetMetrics(null), sessions.ActiveCount);
            }
            catch (Exception ex)
            {
                snapshot.MarkRefreshFailure();
                logger.LogWarning(ex, "Could not refresh the bounded telemetry snapshot.");
            }
        } while (await timer.WaitForNextTickAsync(stoppingToken));
    }
}

static class DashboardTelemetryRegistration
{
    public static IServiceCollection AddDashboardTelemetry(
        this IServiceCollection services,
        DashboardSettings settings,
        IConfiguration configuration)
    {
        services.AddSingleton<DashboardTelemetrySnapshot>();
        services.AddSingleton<DashboardTelemetry>();
        services.AddHostedService<DashboardTelemetryRefreshService>();

        if (!settings.TelemetryEnabled) return services;

        var endpointText = configuration["OTEL_EXPORTER_OTLP_ENDPOINT"];
        if (string.IsNullOrWhiteSpace(endpointText)) endpointText = settings.OtlpEndpoint;
        if (!Uri.TryCreate(endpointText, UriKind.Absolute, out var endpoint) ||
            (endpoint.Scheme != Uri.UriSchemeHttp && endpoint.Scheme != Uri.UriSchemeHttps))
        {
            throw new InvalidOperationException("Dashboard OTLP endpoint must be an absolute HTTP(S) URI.");
        }

        services.AddOpenTelemetry()
            .ConfigureResource(resource => resource
                .AddService(settings.TelemetryServiceName, serviceVersion: "1.0.0")
                .AddAttributes(new Dictionary<string, object>
                {
                    ["service.namespace"] = "TransferUDT",
                    ["deployment.environment.name"] = configuration["DOTNET_ENVIRONMENT"] ?? "Production"
                }))
            .WithMetrics(metrics =>
            {
                metrics.AddMeter(DashboardTelemetry.MeterName)
                    .AddAspNetCoreInstrumentation()
                    .AddRuntimeInstrumentation();
                metrics.AddOtlpExporter(options =>
                {
                    options.Endpoint = endpoint;
                    options.Protocol = OtlpExportProtocol.HttpProtobuf;
                });
            })
            .WithTracing(traces =>
            {
                traces.AddSource(DashboardTelemetry.ActivitySourceName)
                    .AddAspNetCoreInstrumentation(options =>
                    {
                        options.Filter = context => !context.Request.Path.Equals("/health/live");
                        options.RecordException = true;
                    });
                traces.AddOtlpExporter(options =>
                {
                    options.Endpoint = endpoint;
                    options.Protocol = OtlpExportProtocol.HttpProtobuf;
                });
            });
        return services;
    }
}
