using System.Collections.Concurrent;
using System.Net;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using System.Threading.RateLimiting;
using Microsoft.AspNetCore.HttpOverrides;
using Microsoft.Data.Sqlite;

sealed class DashboardStore(DashboardSettings settings, TimeProvider timeProvider)
{
    public void Initialize()
    {
        DashboardDatabaseMaintenance.Initialize(settings.DatabasePath);
    }

    public void UpsertHeartbeat(AgentHeartbeat heartbeat, string remoteAddress)
    {
        var now = timeProvider.GetUtcNow();
        var json = JsonSerializer.Serialize(heartbeat, JsonOptions.Default);
        using var conn = DashboardDatabaseMaintenance.OpenWritableConnection(settings.DatabasePath);
        using var tx = conn.BeginTransaction();
        Execute(conn, tx, """
            INSERT INTO agent_heartbeats(client_id, hostname, remote_address, payload_json, received_at)
            VALUES ($client_id, $hostname, $remote_address, $payload_json, $received_at);
            """, heartbeat.ClientId, heartbeat.Hostname, remoteAddress, json, now);
        Execute(conn, tx, """
            INSERT INTO agent_latest(client_id, hostname, remote_address, payload_json, received_at)
            VALUES ($client_id, $hostname, $remote_address, $payload_json, $received_at)
            ON CONFLICT(client_id) DO UPDATE SET
                hostname = excluded.hostname,
                remote_address = excluded.remote_address,
                payload_json = excluded.payload_json,
                received_at = excluded.received_at;
            """, heartbeat.ClientId, heartbeat.Hostname, remoteAddress, json, now);
        using (var prune = conn.CreateCommand())
        {
            prune.Transaction = tx;
            prune.CommandText = "DELETE FROM agent_heartbeats WHERE received_at < $cutoff;";
            prune.Parameters.AddWithValue("$cutoff", now.AddDays(-settings.HeartbeatRetentionDays).ToString("O"));
            prune.ExecuteNonQuery();
        }
        tx.Commit();
    }

    public List<AgentSummary> GetAgents(int offlineAfterSeconds)
    {
        using var conn = DashboardDatabaseMaintenance.OpenReadOnlyConnection(settings.DatabasePath);
        using var cmd = conn.CreateCommand();
        cmd.CommandText = "SELECT client_id, hostname, remote_address, payload_json, received_at FROM agent_latest ORDER BY client_id;";
        using var reader = cmd.ExecuteReader();
        var items = new List<AgentSummary>();
        while (reader.Read())
        {
            try
            {
                items.Add(ToSummary(reader.GetString(2), reader.GetString(3), reader.GetString(4),
                    offlineAfterSeconds, timeProvider.GetUtcNow()));
            }
            catch (Exception ex) when (ex is JsonException or FormatException or InvalidDataException)
            {
                // One malformed historical row must not hide all healthy Agents.
            }
        }
        return items;
    }

    public AgentSummary? GetAgent(string clientId, int offlineAfterSeconds) =>
        GetAgents(offlineAfterSeconds).FirstOrDefault(a => a.ClientId.Equals(clientId, StringComparison.Ordinal));

    public List<LogLine> GetAgentLogs(string? clientId, string? level, string? query, int limit) =>
        GetAgents(int.MaxValue)
            .Where(a => string.IsNullOrWhiteSpace(clientId) || a.ClientId.Equals(clientId, StringComparison.OrdinalIgnoreCase))
            .SelectMany(a => a.RecentLogs.Select(line => ParseLogLine("agent", a.ClientId, line, timeProvider.GetUtcNow())))
            .Where(l => FilterLog(l, level, query))
            .OrderByDescending(l => l.Timestamp)
            .Take(limit)
            .ToList();

    public List<ObservabilityAlert> GetAlerts(int offlineAfterSeconds, long lowDiskWarningBytes, int limit)
    {
        var alerts = new List<ObservabilityAlert>();
        foreach (var agent in GetAgents(offlineAfterSeconds))
        {
            if (!agent.IsOnline)
                alerts.Add(new("WARN", "agent", agent.ClientId, "Agent offline.", agent.LastHeartbeatAt));
            if (!agent.ServiceStatus.Equals("running", StringComparison.OrdinalIgnoreCase))
                alerts.Add(new("WARN", "agent", agent.ClientId, $"Estado do servico: '{agent.ServiceStatus}'.", agent.LastHeartbeatAt));
            if (agent.FailedFiles > 0)
                alerts.Add(new("ERROR", "agent", agent.ClientId, $"{agent.FailedFiles} arquivo(s) com falha.", agent.LastHeartbeatAt));
            if (lowDiskWarningBytes > 0 && agent.DiskFreeBytes >= 0 && agent.DiskFreeBytes < lowDiskWarningBytes)
                alerts.Add(new("WARN", "agent", agent.ClientId, "Espaco livre em disco abaixo do limite configurado.", agent.LastHeartbeatAt));
        }
        return alerts
            .OrderBy(a => a.Severity == "ERROR" ? 0 : 1)
            .ThenByDescending(a => a.At)
            .Take(limit)
            .ToList();
    }

    public HealthComponent GetHealthComponent()
    {
        try
        {
            DashboardDatabaseMaintenance.ValidateCurrentSchema(settings.DatabasePath);
            return new("dashboardDatabase", "healthy", "Banco do Dashboard integro e com esquema compativel.");
        }
        catch
        {
            return new("dashboardDatabase", "unhealthy", "Banco do Dashboard ausente, corrompido ou com esquema incompativel.");
        }
    }

    public long CountHeartbeats(int windowHours)
    {
        using var conn = DashboardDatabaseMaintenance.OpenReadOnlyConnection(settings.DatabasePath);
        using var cmd = conn.CreateCommand();
        cmd.CommandText = "SELECT COUNT(*) FROM agent_heartbeats WHERE received_at >= $cutoff;";
        cmd.Parameters.AddWithValue("$cutoff", timeProvider.GetUtcNow().AddHours(-windowHours).ToString("O"));
        return Convert.ToInt64(cmd.ExecuteScalar() ?? 0L);
    }

    public List<AgentTrendPoint> GetTrend(int windowHours, int bucketMinutes)
    {
        var maxPoints = 200;
        var effectiveBucketMinutes = Math.Max(bucketMinutes, (int)Math.Ceiling(windowHours * 60d / maxPoints));
        var cutoff = timeProvider.GetUtcNow().AddHours(-windowHours);
        using var conn = DashboardDatabaseMaintenance.OpenReadOnlyConnection(settings.DatabasePath);
        using var cmd = conn.CreateCommand();
        cmd.CommandText = "SELECT payload_json, received_at FROM agent_heartbeats WHERE received_at >= $cutoff ORDER BY received_at;";
        cmd.Parameters.AddWithValue("$cutoff", cutoff.ToString("O"));
        using var reader = cmd.ExecuteReader();
        var samples = new List<(AgentHeartbeat Heartbeat, DateTimeOffset ReceivedAt)>();
        while (reader.Read())
        {
            try
            {
                var heartbeat = JsonSerializer.Deserialize<AgentHeartbeat>(reader.GetString(0), JsonOptions.Default);
                if (heartbeat is not null)
                    samples.Add((heartbeat, DateTimeOffset.Parse(reader.GetString(1))));
            }
            catch (JsonException)
            {
                // Ignore one malformed historical sample without hiding current health.
            }
        }

        var bucketSeconds = effectiveBucketMinutes * 60L;
        return samples
            .GroupBy(sample => sample.ReceivedAt.ToUnixTimeSeconds() / bucketSeconds * bucketSeconds)
            .OrderBy(group => group.Key)
            .Select(group =>
            {
                var latestByAgent = group
                    .GroupBy(sample => sample.Heartbeat.ClientId, StringComparer.Ordinal)
                    .Select(agent => agent.OrderByDescending(sample => sample.ReceivedAt).First().Heartbeat)
                    .ToList();
                var freeDiskValues = latestByAgent.Select(agent => agent.DiskFreeBytes).Where(bytes => bytes >= 0).ToList();
                return new AgentTrendPoint(
                    DateTimeOffset.FromUnixTimeSeconds(group.Key),
                    latestByAgent.Count,
                    latestByAgent.Sum(agent => (long)agent.PendingFiles),
                    latestByAgent.Sum(agent => (long)agent.FailedFiles),
                    freeDiskValues.Count == 0 ? 0 : freeDiskValues.Min());
            })
            .ToList();
    }

    private static void Execute(SqliteConnection conn, SqliteTransaction tx, string sql, string clientId, string hostname, string remoteAddress, string json, DateTimeOffset receivedAt)
    {
        using var cmd = conn.CreateCommand();
        cmd.Transaction = tx;
        cmd.CommandText = sql;
        cmd.Parameters.AddWithValue("$client_id", clientId);
        cmd.Parameters.AddWithValue("$hostname", hostname);
        cmd.Parameters.AddWithValue("$remote_address", remoteAddress);
        cmd.Parameters.AddWithValue("$payload_json", json);
        cmd.Parameters.AddWithValue("$received_at", receivedAt.ToString("O"));
        cmd.ExecuteNonQuery();
    }

    private static AgentSummary ToSummary(string remoteAddress, string payloadJson, string receivedAtRaw,
        int offlineAfterSeconds, DateTimeOffset now)
    {
        var heartbeat = JsonSerializer.Deserialize<AgentHeartbeat>(payloadJson, JsonOptions.Default) ?? throw new InvalidDataException("Invalid heartbeat payload.");
        var receivedAt = DateTimeOffset.Parse(receivedAtRaw);
        DateTimeOffset? lastTransferAt = null;
        if (DateTimeOffset.TryParse(heartbeat.LastTransferAt, out var parsedLastTransferAt))
            lastTransferAt = parsedLastTransferAt;
        return new AgentSummary(
            heartbeat.ClientId,
            heartbeat.Hostname,
            remoteAddress,
            heartbeat.AgentVersion,
            heartbeat.ServiceStatus,
            receivedAt,
            now - receivedAt <= TimeSpan.FromSeconds(offlineAfterSeconds),
            heartbeat.UptimeSeconds,
            heartbeat.PendingFiles,
            heartbeat.ProcessedFiles,
            heartbeat.FailedFiles,
            heartbeat.DiskFreeBytes,
            lastTransferAt,
            heartbeat.WatchedDirs,
            heartbeat.RecentErrors,
            heartbeat.RecentLogs);
    }

    internal static LogLine ParseLogLine(string source, string? clientId, string line, DateTimeOffset? now = null)
    {
        var level = line.Contains(" error", StringComparison.OrdinalIgnoreCase) || line.Contains("[error", StringComparison.OrdinalIgnoreCase) ? "ERROR" :
                    line.Contains(" warn", StringComparison.OrdinalIgnoreCase) || line.Contains("[warn", StringComparison.OrdinalIgnoreCase) ? "WARN" :
                    "INFO";
        return new LogLine(now ?? DateTimeOffset.UtcNow, source, clientId, level, line);
    }

    internal static bool FilterLog(LogLine line, string? level, string? query) =>
        (string.IsNullOrWhiteSpace(level) || line.Level.Equals(level, StringComparison.OrdinalIgnoreCase)) &&
        (string.IsNullOrWhiteSpace(query) || line.Message.Contains(query, StringComparison.OrdinalIgnoreCase));
}
