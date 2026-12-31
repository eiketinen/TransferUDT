sealed record HealthComponent(string Name, string Status, string Message);

sealed record HealthSnapshot(
    DateTimeOffset GeneratedAt,
    string Status,
    IReadOnlyList<HealthComponent> Components);

sealed record ObservabilityAlert(
    string Severity,
    string Source,
    string? ClientId,
    string Message,
    DateTimeOffset At);

sealed record AgentTrendPoint(
    DateTimeOffset Timestamp,
    int ReportingAgents,
    long PendingFiles,
    long FailedFiles,
    long MinimumDiskFreeBytes);

sealed record ServerMetrics(
    long CompletedTransfersTotal,
    long CompletedTransfersInWindow,
    long ErrorEventsInWindow,
    long PendingChunks,
    long FailedChunks,
    long StoredChunks,
    string? LastCompletedAt);

sealed record MetricsSnapshot(
    DateTimeOffset GeneratedAt,
    int WindowHours,
    int AutoRefreshSeconds,
    int AgentsOnline,
    int AgentsOffline,
    long PendingFiles,
    long ProcessedFiles,
    long FailedFiles,
    long MinimumDiskFreeBytes,
    long HeartbeatSamples,
    ServerMetrics Server,
    IReadOnlyList<AgentTrendPoint> Trend,
    IReadOnlyList<ObservabilityAlert> Alerts);

sealed class ObservabilityService(
    DashboardStore dashboardStore,
    ServerReadModel server,
    DashboardSettings settings,
    TimeProvider timeProvider)
{
    public HealthSnapshot GetHealth()
    {
        var dashboardDatabase = dashboardStore.GetHealthComponent();
        var components = new List<HealthComponent> { dashboardDatabase };
        components.AddRange(server.GetHealthComponents());

        if (dashboardDatabase.Status == "unhealthy")
        {
            components.Add(new("agents", "unhealthy", "Estado dos Agents indisponivel porque o banco do Dashboard nao esta saudavel."));
        }
        else
        {
            try
            {
                var agents = dashboardStore.GetAgents(settings.AgentOfflineAfterSeconds);
                components.Add(agents.Count == 0
                    ? new("agents", "degraded", "Nenhum heartbeat de Agent foi recebido.")
                    : agents.Any(agent => !agent.IsOnline)
                        ? new("agents", "degraded", $"{agents.Count(agent => !agent.IsOnline)} Agent(s) offline.")
                        : new("agents", "healthy", "Todos os Agents conhecidos estao reportando."));
            }
            catch
            {
                components.Add(new("agents", "unhealthy", "Estado dos Agents indisponivel para leitura."));
            }
        }

        var status = components.Any(component => component.Status == "unhealthy")
            ? "unhealthy"
            : components.Any(component => component.Status == "degraded")
                ? "degraded"
                : "healthy";
        return new(timeProvider.GetUtcNow(), status, components);
    }

    public MetricsSnapshot GetMetrics(int? requestedWindowHours)
    {
        var windowHours = Math.Clamp(requestedWindowHours ?? settings.MetricsWindowHours, 1, 168);
        var agents = dashboardStore.GetAgents(settings.AgentOfflineAfterSeconds);
        var diskValues = agents.Select(agent => agent.DiskFreeBytes).Where(bytes => bytes >= 0).ToList();
        return new(
            timeProvider.GetUtcNow(),
            windowHours,
            settings.AutoRefreshSeconds,
            agents.Count(agent => agent.IsOnline),
            agents.Count(agent => !agent.IsOnline),
            agents.Sum(agent => (long)agent.PendingFiles),
            agents.Sum(agent => (long)agent.ProcessedFiles),
            agents.Sum(agent => (long)agent.FailedFiles),
            diskValues.Count == 0 ? -1 : diskValues.Min(),
            dashboardStore.CountHeartbeats(windowHours),
            server.GetMetrics(windowHours),
            dashboardStore.GetTrend(windowHours, settings.MetricsBucketMinutes),
            dashboardStore.GetAlerts(settings.AgentOfflineAfterSeconds, settings.LowDiskWarningBytes, 50));
    }
}
