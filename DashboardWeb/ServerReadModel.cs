using System.Collections.Concurrent;
using System.Net;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using System.Threading.RateLimiting;
using Microsoft.AspNetCore.HttpOverrides;
using Microsoft.Data.Sqlite;

sealed class ServerReadModel(DashboardSettings settings)
{
    private const int CurrentSchemaVersion = 1;
    private const int ApplicationId = DashboardDatabaseMaintenance.ServerApplicationId;

    public object GetStatus()
    {
        var dbExists = File.Exists(settings.ServerDatabasePath);
        var logExists = File.Exists(settings.ServerLogPath);
        var reconstructed = 0L;
        var chunks = 0L;
        var errors = 0L;
        if (dbExists)
        {
            using var conn = OpenReadOnly();
            ValidateSchema(conn);
            reconstructed = Scalar(conn, "SELECT COUNT(*) FROM reconstructed_files;");
            chunks = Scalar(conn, "SELECT COUNT(*) FROM chunks;");
            errors = Scalar(conn, "SELECT COUNT(*) FROM error_logs;");
        }
        return new { dbExists, logExists, reconstructedFiles = reconstructed, chunks, errors };
    }

    public List<object> GetTransfers(int limit)
    {
        if (!File.Exists(settings.ServerDatabasePath)) return [];
        using var conn = OpenReadOnly();
        ValidateSchema(conn);
        using var cmd = conn.CreateCommand();
        cmd.CommandText = """
            SELECT client_address, filename, reconstructed_path, created_at
            FROM reconstructed_files
            ORDER BY created_at DESC
            LIMIT $limit;
            """;
        cmd.Parameters.AddWithValue("$limit", limit);
        using var reader = cmd.ExecuteReader();
        var items = new List<object>();
        while (reader.Read())
        {
            items.Add(new
            {
                clientId = reader.GetString(0),
                filename = reader.GetString(1),
                reconstructedPath = reader.GetString(2),
                completedAt = reader.GetString(3),
                status = "completed"
            });
        }
        return items;
    }

    public List<HealthComponent> GetHealthComponents()
    {
        var components = new List<HealthComponent>();
        if (!File.Exists(settings.ServerDatabasePath))
        {
            components.Add(new("serverDatabase", "unhealthy", "Banco do Server nao encontrado."));
        }
        else
        {
            try
            {
                using var conn = OpenReadOnly();
                ValidateDatabase(conn);
                components.Add(new("serverDatabase", "healthy", "Banco do Server integro e com esquema compativel."));
            }
            catch
            {
                components.Add(new("serverDatabase", "unhealthy", "Banco do Server corrompido, indisponivel ou com esquema incompativel."));
            }
        }
        components.Add(File.Exists(settings.ServerLogPath)
            ? new("serverLog", "healthy", "Log do Server disponivel.")
            : new("serverLog", "degraded", "Log do Server nao encontrado."));
        return components;
    }

    public ServerMetrics GetMetrics(int windowHours)
    {
        using var conn = OpenReadOnly();
        ValidateSchema(conn);
        var modifier = $"-{windowHours} hours";
        return new(
            Scalar(conn, "SELECT COUNT(*) FROM reconstructed_files;"),
            Scalar(conn, "SELECT COUNT(*) FROM reconstructed_files WHERE created_at >= datetime('now', $window);", modifier),
            Scalar(conn, "SELECT COUNT(*) FROM error_logs WHERE created_at >= datetime('now', $window);", modifier),
            Scalar(conn, "SELECT COUNT(*) FROM chunks WHERE status = 'pending';"),
            Scalar(conn, "SELECT COUNT(*) FROM chunks WHERE status = 'failed';"),
            Scalar(conn, "SELECT COUNT(*) FROM chunks;"),
            ScalarText(conn, "SELECT MAX(created_at) FROM reconstructed_files;"));
    }

    public List<LogLine> GetServerLogs(string? level, string? query, int limit) =>
        TailLines(settings.ServerLogPath, limit)
            .Select(line => DashboardStore.ParseLogLine("server", null, line))
            .Where(l => DashboardStore.FilterLog(l, level, query))
            .OrderByDescending(l => l.Timestamp)
            .Take(limit)
            .ToList();

    private static long Scalar(SqliteConnection connection, string sql, string? window = null)
    {
        using var command = connection.CreateCommand();
        command.CommandText = sql;
        if (window is not null) command.Parameters.AddWithValue("$window", window);
        return Convert.ToInt64(command.ExecuteScalar() ?? 0L);
    }

    private static string? ScalarText(SqliteConnection connection, string sql)
    {
        using var command = connection.CreateCommand();
        command.CommandText = sql;
        var value = command.ExecuteScalar();
        return value is null or DBNull ? null : Convert.ToString(value);
    }

    private SqliteConnection OpenReadOnly()
    {
        if (!File.Exists(settings.ServerDatabasePath))
            throw new FileNotFoundException("Server SQLite database was not found.", settings.ServerDatabasePath);
        var builder = new SqliteConnectionStringBuilder
        {
            DataSource = settings.ServerDatabasePath,
            Mode = SqliteOpenMode.ReadOnly,
            Cache = SqliteCacheMode.Private,
            Pooling = false,
            DefaultTimeout = 5
        };
        var conn = new SqliteConnection(builder.ToString());
        try
        {
            conn.Open();
            using var command = conn.CreateCommand();
            command.CommandText = "PRAGMA busy_timeout = 5000; PRAGMA query_only = ON;";
            command.ExecuteNonQuery();
            return conn;
        }
        catch
        {
            conn.Dispose();
            throw;
        }
    }

    private static void ValidateDatabase(SqliteConnection connection)
    {
        using (var integrity = connection.CreateCommand())
        {
            integrity.CommandText = "PRAGMA integrity_check;";
            var result = Convert.ToString(integrity.ExecuteScalar()) ?? "unknown";
            if (!string.Equals(result, "ok", StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException($"Server SQLite integrity_check failed: {result}");
        }

        ValidateSchema(connection);
    }

    private static void ValidateSchema(SqliteConnection connection)
    {
        using (var version = connection.CreateCommand())
        {
            version.CommandText = "PRAGMA user_version;";
            var value = Convert.ToInt32(version.ExecuteScalar());
            if (value != CurrentSchemaVersion)
                throw new InvalidDataException($"Server SQLite schema version {value} is not supported.");
        }

        using (var identity = connection.CreateCommand())
        {
            identity.CommandText = "PRAGMA application_id;";
            var value = Convert.ToInt32(identity.ExecuteScalar());
            if (value != ApplicationId)
                throw new InvalidDataException($"Server SQLite application_id {value} is not supported.");
        }

        RequireColumns(connection, "chunks",
            "id", "client_address", "filename", "chunk_number", "total_chunk",
            "hash", "file_path", "status", "retries", "transfer_id",
            "chunk_offset", "chunk_size", "total_file_size", "created_at");
        RequireColumns(connection, "reconstructed_files",
            "id", "client_address", "filename", "reconstructed_path", "transfer_id", "created_at");
        RequireColumns(connection, "error_logs",
            "id", "error_message", "error_code", "severity", "stack_trace", "created_at");
    }

    private static void RequireColumns(SqliteConnection connection, string tableName, params string[] expected)
    {
        using var command = connection.CreateCommand();
        command.CommandText = $"PRAGMA table_info({tableName});";
        using var reader = command.ExecuteReader();
        var columns = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        while (reader.Read()) columns.Add(reader.GetString(1));
        var missing = expected.Where(column => !columns.Contains(column)).ToArray();
        if (missing.Length > 0)
            throw new InvalidDataException($"Server SQLite table '{tableName}' is missing required columns: {string.Join(", ", missing)}.");
    }

    private static IEnumerable<string> TailLines(string path, int limit)
    {
        if (!File.Exists(path)) yield break;

        string[] lines;
        try
        {
            using var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var reader = new StreamReader(stream, Encoding.UTF8, detectEncodingFromByteOrderMarks: true);
            var queue = new Queue<string>(limit);
            while (reader.ReadLine() is { } line)
            {
                if (queue.Count == limit)
                    queue.Dequeue();
                queue.Enqueue(line);
            }
            lines = queue.ToArray();
        }
        catch
        {
            yield break;
        }

        foreach (var line in lines)
            yield return line;
    }
}
