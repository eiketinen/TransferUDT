using System.Collections.Concurrent;
using System.Net;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using System.Threading.RateLimiting;
using Microsoft.AspNetCore.HttpOverrides;
using Microsoft.Data.Sqlite;

sealed class RequestBodyTooLargeException : Exception
{
}
sealed class DashboardSettings
{
    public string BindAddress { get; set; } = "0.0.0.0";
    public int HttpsPort { get; set; } = 8443;
    public bool RequireHttps { get; set; } = true;
    public string DatabasePath { get; set; } = "C:/TransferUDT/Dashboard/db/dashboard.db";
    public string ServerDatabasePath { get; set; } = "C:/TransferUDT/Server/db/server.db";
    public string ServerLogPath { get; set; } = "C:/TransferUDT/Server/log/server.log";
    public string LogPath { get; set; } = "C:/ProgramData/TransferUDT/Dashboard/logs/dashboard.log";
    public string CertificatePath { get; set; } = "C:/ProgramData/TransferUDT/Dashboard/certs/dashboard.pfx";
    public string CertificatePasswordEnv { get; set; } = "TRANSFERUDT_DASHBOARD_CERT_PASSWORD";
    public string OperatorPasswordEnv { get; set; } = "TRANSFERUDT_DASHBOARD_OPERATOR_PASSWORD";
    public int HeartbeatSkewSeconds { get; set; } = 300;
    public int AgentOfflineAfterSeconds { get; set; } = 60;
    public int HeartbeatRetentionDays { get; set; } = 30;
    public int MetricsWindowHours { get; set; } = 24;
    public int MetricsBucketMinutes { get; set; } = 60;
    public long LowDiskWarningBytes { get; set; } = 5L * 1024 * 1024 * 1024;
    public int AutoRefreshSeconds { get; set; } = 30;
    public int MaxLoginBodyBytes { get; set; } = 4 * 1024;
    public int MaxHeartbeatBodyBytes { get; set; } = 256 * 1024;
    public int MaxRequestHeadersBytes { get; set; } = 16 * 1024;
    public int MaxHeartbeatArrayItems { get; set; } = 64;
    public int MaxHeartbeatStringLength { get; set; } = 2 * 1024;
    public int MaxTrackedNonces { get; set; } = 10_000;
    public int MaxSessions { get; set; } = 1_024;
    public int SessionLifetimeHours { get; set; } = 8;
    public int LoginRateLimitPermitCount { get; set; } = 5;
    public int LoginRateLimitWindowSeconds { get; set; } = 60;
    public int HeartbeatRateLimitPermitCount { get; set; } = 120;
    public int HeartbeatRateLimitWindowSeconds { get; set; } = 60;
    public bool TelemetryEnabled { get; set; } = false;
    public string TelemetryServiceName { get; set; } = "transferudt-dashboard";
    public string OtlpEndpoint { get; set; } = "http://127.0.0.1:4318";
    public int TelemetryRefreshSeconds { get; set; } = 30;
    public Dictionary<string, string> AgentPublicKeys { get; set; } = new();

    public void Normalize()
    {
        if (HttpsPort <= 0 || HttpsPort > 65535) HttpsPort = 8443;
        if (HeartbeatSkewSeconds <= 0) HeartbeatSkewSeconds = 300;
        if (AgentOfflineAfterSeconds <= 0) AgentOfflineAfterSeconds = 60;
        HeartbeatRetentionDays = Math.Clamp(HeartbeatRetentionDays, 1, 3650);
        MetricsWindowHours = Math.Clamp(MetricsWindowHours, 1, 168);
        MetricsBucketMinutes = Math.Clamp(MetricsBucketMinutes, 5, 1440);
        if (LowDiskWarningBytes < 0) LowDiskWarningBytes = 0;
        AutoRefreshSeconds = Math.Clamp(AutoRefreshSeconds, 10, 3600);
        MaxLoginBodyBytes = Math.Clamp(MaxLoginBodyBytes, 512, 64 * 1024);
        MaxHeartbeatBodyBytes = Math.Clamp(MaxHeartbeatBodyBytes, 4 * 1024, 4 * 1024 * 1024);
        MaxRequestHeadersBytes = Math.Clamp(MaxRequestHeadersBytes, 4 * 1024, 64 * 1024);
        MaxHeartbeatArrayItems = Math.Clamp(MaxHeartbeatArrayItems, 1, 1_024);
        MaxHeartbeatStringLength = Math.Clamp(MaxHeartbeatStringLength, 64, 64 * 1024);
        MaxTrackedNonces = Math.Clamp(MaxTrackedNonces, 100, 1_000_000);
        MaxSessions = Math.Clamp(MaxSessions, 1, 100_000);
        SessionLifetimeHours = Math.Clamp(SessionLifetimeHours, 1, 168);
        LoginRateLimitPermitCount = Math.Clamp(LoginRateLimitPermitCount, 1, 10_000);
        LoginRateLimitWindowSeconds = Math.Clamp(LoginRateLimitWindowSeconds, 1, 3_600);
        HeartbeatRateLimitPermitCount = Math.Clamp(HeartbeatRateLimitPermitCount, 1, 1_000_000);
        HeartbeatRateLimitWindowSeconds = Math.Clamp(HeartbeatRateLimitWindowSeconds, 1, 3_600);
        TelemetryServiceName = string.IsNullOrWhiteSpace(TelemetryServiceName)
            ? "transferudt-dashboard"
            : TelemetryServiceName.Trim();
        if (TelemetryServiceName.Length > 128) TelemetryServiceName = TelemetryServiceName[..128];
        OtlpEndpoint = string.IsNullOrWhiteSpace(OtlpEndpoint)
            ? "http://127.0.0.1:4318"
            : OtlpEndpoint.Trim();
        TelemetryRefreshSeconds = Math.Clamp(TelemetryRefreshSeconds, 5, 3_600);
        AgentPublicKeys ??= new Dictionary<string, string>();
    }
}

sealed record LoginRequest(string? Password = null);

sealed record AgentHeartbeat(
    string ClientId,
    string Hostname,
    string AgentVersion,
    string ServiceStatus,
    long UptimeSeconds,
    string[] WatchedDirs,
    int PendingFiles,
    int ProcessedFiles,
    int FailedFiles,
    long DiskFreeBytes,
    string? LastTransferAt,
    string[] RecentErrors,
    string[] RecentLogs);

sealed record AgentSummary(
    string ClientId,
    string Hostname,
    string RemoteAddress,
    string AgentVersion,
    string ServiceStatus,
    DateTimeOffset LastHeartbeatAt,
    bool IsOnline,
    long UptimeSeconds,
    int PendingFiles,
    int ProcessedFiles,
    int FailedFiles,
    long DiskFreeBytes,
    DateTimeOffset? LastTransferAt,
    string[] WatchedDirs,
    string[] RecentErrors,
    string[] RecentLogs);

sealed record LogLine(DateTimeOffset Timestamp, string Source, string? ClientId, string Level, string Message);

static class JsonOptions
{
    public static readonly JsonSerializerOptions Default = new(JsonSerializerDefaults.Web);
}
