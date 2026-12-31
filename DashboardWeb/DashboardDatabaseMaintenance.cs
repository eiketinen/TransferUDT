using System.Security.Cryptography;
using Microsoft.Data.Sqlite;

sealed record DashboardDatabaseInitializationResult(int SchemaVersion, string? BackupPath);

static class DashboardDatabaseMaintenance
{
    public const int CurrentSchemaVersion = 1;
    public const int ApplicationId = 0x54554442; // TUDB
    public const int AgentApplicationId = 0x54554147; // TUAG
    public const int ServerApplicationId = 0x54555352; // TUSR
    public const int DrillApplicationId = 0x54554452; // TUDR
    private static readonly string[] SidecarSuffixes = ["-wal", "-shm", "-journal"];

    public static DashboardDatabaseInitializationResult Initialize(string databasePath)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(databasePath);
        Directory.CreateDirectory(Path.GetDirectoryName(databasePath) ?? ".");

        using var connection = OpenWritableConnection(databasePath);
        using var transaction = connection.BeginTransaction(deferred: false);
        try
        {
            // BeginTransaction(deferred: false) is BEGIN IMMEDIATE. Keep this
            // writer lock from inspection/backup through final validation.
            AssertIntegrity(connection, databasePath, transaction);
            var version = ReadUserVersion(connection, transaction);
            if (version < 0)
                throw new InvalidDataException("Dashboard database schema version cannot be negative.");
            if (version > CurrentSchemaVersion)
            {
                throw new InvalidDataException(
                    $"Dashboard database schema version {version} is newer than supported version {CurrentSchemaVersion}.");
            }

            var applicationId = ReadApplicationId(connection, transaction);
            if (version == CurrentSchemaVersion)
            {
                RequireApplicationId(applicationId, ApplicationId, "Dashboard");
                ValidateSchema(connection, transaction);
                transaction.Commit();
                return new(version, null);
            }

            if (applicationId != 0)
                throw new InvalidDataException("Legacy Dashboard database has an unexpected application_id.");

            string? backupPath = null;
            if (HasApplicationSchema(connection, transaction))
            {
                ValidateLegacyDashboardFingerprint(connection, transaction);
                backupPath = CreateBackup(databasePath, version, CurrentSchemaVersion);
            }
            ApplyVersionOne(connection, transaction);
            Execute(connection, transaction, $"PRAGMA application_id = {ApplicationId};");
            Execute(connection, transaction, $"PRAGMA user_version = {CurrentSchemaVersion};");
            RequireApplicationId(ReadApplicationId(connection, transaction), ApplicationId, "Dashboard");
            ValidateSchema(connection, transaction);
            AssertIntegrity(connection, databasePath, transaction);
            transaction.Commit();
            return new(CurrentSchemaVersion, backupPath);
        }
        catch
        {
            try { transaction.Rollback(); } catch { }
            throw;
        }
    }

    public static SqliteConnection OpenWritableConnection(string databasePath)
    {
        var builder = new SqliteConnectionStringBuilder
        {
            DataSource = databasePath,
            Mode = SqliteOpenMode.ReadWriteCreate,
            Pooling = false,
            DefaultTimeout = 5
        };
        var connection = new SqliteConnection(builder.ToString());
        try
        {
            connection.Open();
            Execute(connection, null, "PRAGMA busy_timeout = 5000;");
            Execute(connection, null, "PRAGMA journal_mode = WAL;");
            Execute(connection, null, "PRAGMA synchronous = FULL;");
            return connection;
        }
        catch
        {
            connection.Dispose();
            throw;
        }
    }

    public static string CheckIntegrity(string databasePath)
    {
        using var connection = OpenReadOnlyConnection(databasePath);
        return ReadIntegrity(connection);
    }

    public static int GetUserVersion(string databasePath)
    {
        using var connection = OpenReadOnlyConnection(databasePath);
        return ReadUserVersion(connection);
    }

    public static int GetApplicationId(string databasePath)
    {
        using var connection = OpenReadOnlyConnection(databasePath);
        return ReadApplicationId(connection);
    }

    public static void ValidateCurrentSchema(string databasePath)
    {
        using var connection = OpenReadOnlyConnection(databasePath);
        AssertIntegrity(connection, databasePath);
        var version = ReadUserVersion(connection);
        if (version != CurrentSchemaVersion)
        {
            throw new InvalidDataException(
                $"Dashboard database schema version {version} does not match required version {CurrentSchemaVersion}.");
        }
        RequireApplicationId(ReadApplicationId(connection), ApplicationId, "Dashboard");
        ValidateSchema(connection);
    }

    public static void Restore(string backupPath, string databasePath)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(backupPath);
        ArgumentException.ThrowIfNullOrWhiteSpace(databasePath);
        if (!File.Exists(backupPath)) throw new FileNotFoundException("SQLite backup was not found.", backupPath);
        ValidateBackupHash(backupPath);

        using (var backup = OpenReadOnlyConnection(backupPath))
        {
            AssertIntegrity(backup, backupPath);
            var version = ReadUserVersion(backup);
            if (version < 0 || version > CurrentSchemaVersion)
                throw new InvalidDataException($"Backup schema version {version} is not supported.");
            ValidateDashboardFingerprint(backup, version, backupPath);
        }

        if (File.Exists(databasePath))
        {
            try
            {
                using var current = OpenReadOnlyConnection(databasePath);
                AssertIntegrity(current, databasePath);
                var currentVersion = ReadUserVersion(current);
                ValidateDashboardFingerprint(current, currentVersion, databasePath);
            }
            catch (SqliteException)
            {
                // A corrupt/unreadable target may be recovered. A readable
                // target with a foreign or unknown identity is rejected.
            }
        }

        if (!File.Exists(databasePath))
        {
            var orphanedSidecars = SidecarSuffixes
                .Select(suffix => databasePath + suffix)
                .Where(File.Exists)
                .ToArray();
            if (orphanedSidecars.Length > 0)
            {
                throw new InvalidDataException(
                    "SQLite restore refused orphaned sidecar files without the primary database.");
            }
        }

        Directory.CreateDirectory(Path.GetDirectoryName(databasePath) ?? ".");
        var temporaryPath = databasePath + ".restore-" + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            using (var source = OpenReadOnlyConnection(backupPath))
            using (var destination = OpenWritableConnection(temporaryPath))
            {
                source.BackupDatabase(destination);
                FinalizeStandaloneDatabase(destination);
            }
            if (!string.Equals(CheckIntegrity(temporaryPath), "ok", StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException("Restored SQLite database failed integrity_check.");
            using (var staged = OpenReadOnlyConnection(temporaryPath))
            {
                ValidateDashboardFingerprint(staged, ReadUserVersion(staged), temporaryPath);
            }

            var preservedFiles = new List<(string Current, string Preserved)>();
            if (File.Exists(databasePath))
            {
                var preserved = databasePath + ".pre-restore-" +
                    DateTimeOffset.UtcNow.ToString("yyyyMMddTHHmmssfffZ");
                try
                {
                    var filesToPreserve = new List<(string Current, string Archived)>
                    {
                        (databasePath, preserved)
                    };
                    filesToPreserve.AddRange(SidecarSuffixes.Select(suffix =>
                        (databasePath + suffix, preserved + suffix)));
                    foreach (var (current, archived) in filesToPreserve)
                    {
                        if (!File.Exists(current)) continue;
                        File.Move(current, archived);
                        preservedFiles.Add((current, archived));
                    }
                }
                catch
                {
                    RollBackPreservedFiles(preservedFiles);
                    throw;
                }
            }
            try
            {
                File.Move(temporaryPath, databasePath);
            }
            catch
            {
                RollBackPreservedFiles(preservedFiles);
                throw;
            }
        }
        finally
        {
            if (File.Exists(temporaryPath)) File.Delete(temporaryPath);
            foreach (var suffix in SidecarSuffixes) DeleteSidecar(temporaryPath, suffix);
        }
    }

    private static void ApplyVersionOne(SqliteConnection connection, SqliteTransaction transaction)
    {
        EnsureHistoryTable(connection, transaction);
        EnsureLatestTable(connection, transaction);
        Execute(connection, transaction,
            "CREATE INDEX IF NOT EXISTS idx_agent_heartbeats_client_time ON agent_heartbeats(client_id, received_at);");
        Execute(connection, transaction,
            "CREATE INDEX IF NOT EXISTS idx_agent_heartbeats_time ON agent_heartbeats(received_at);");
    }

    private static void EnsureHistoryTable(SqliteConnection connection, SqliteTransaction transaction)
    {
        const string createSql = """
            CREATE TABLE agent_heartbeats (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                client_id TEXT NOT NULL,
                hostname TEXT NOT NULL,
                remote_address TEXT NOT NULL,
                payload_json TEXT NOT NULL,
                received_at TEXT NOT NULL
            );
            """;
        if (!TableExists(connection, transaction, "agent_heartbeats"))
        {
            Execute(connection, transaction, createSql);
            return;
        }
        RequireColumns(connection, transaction, "agent_heartbeats",
            "client_id", "hostname", "remote_address", "payload_json", "received_at");
    }

    private static void EnsureLatestTable(SqliteConnection connection, SqliteTransaction transaction)
    {
        const string createSql = """
            CREATE TABLE agent_latest (
                client_id TEXT PRIMARY KEY,
                hostname TEXT NOT NULL,
                remote_address TEXT NOT NULL,
                payload_json TEXT NOT NULL,
                received_at TEXT NOT NULL
            );
            """;
        if (!TableExists(connection, transaction, "agent_latest"))
        {
            Execute(connection, transaction, createSql);
            return;
        }

        RequireColumns(connection, transaction, "agent_latest",
            "client_id", "hostname", "remote_address", "payload_json", "received_at");
        if (ClientIdIsPrimaryKey(connection, transaction, "agent_latest")) return;

        Execute(connection, transaction, "ALTER TABLE agent_latest RENAME TO agent_latest_legacy_v0;");
        Execute(connection, transaction, createSql);
        Execute(connection, transaction, """
            INSERT INTO agent_latest(client_id, hostname, remote_address, payload_json, received_at)
            SELECT legacy.client_id, legacy.hostname, legacy.remote_address, legacy.payload_json, legacy.received_at
            FROM agent_latest_legacy_v0 AS legacy
            WHERE legacy.rowid = (
                SELECT candidate.rowid
                FROM agent_latest_legacy_v0 AS candidate
                WHERE candidate.client_id = legacy.client_id
                ORDER BY candidate.received_at DESC, candidate.rowid DESC
                LIMIT 1
            );
            """);
        Execute(connection, transaction, "DROP TABLE agent_latest_legacy_v0;");
    }

    private static string CreateBackup(string databasePath, int fromVersion, int toVersion)
    {
        var directory = Path.Combine(Path.GetDirectoryName(databasePath) ?? ".", "backups");
        Directory.CreateDirectory(directory);
        var name = Path.GetFileName(databasePath);
        var backupPath = Path.Combine(directory,
            $"{name}.v{fromVersion}-to-v{toVersion}.{DateTimeOffset.UtcNow:yyyyMMddTHHmmssfffZ}.{Guid.NewGuid():N}.sqlite");
        using (var source = OpenReadOnlyConnection(databasePath))
        using (var destination = OpenWritableConnection(backupPath))
        {
            source.BackupDatabase(destination);
            FinalizeStandaloneDatabase(destination);
        }
        if (!string.Equals(CheckIntegrity(backupPath), "ok", StringComparison.OrdinalIgnoreCase))
        {
            File.Delete(backupPath);
            throw new InvalidDataException("SQLite migration backup failed integrity_check.");
        }

        var hash = HashFile(backupPath);
        File.WriteAllText(backupPath + ".sha256", $"{hash}  {Path.GetFileName(backupPath)}{Environment.NewLine}");
        return backupPath;
    }

    public static SqliteConnection OpenReadOnlyConnection(string databasePath)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(databasePath);
        if (!File.Exists(databasePath))
            throw new FileNotFoundException("SQLite database was not found.", databasePath);
        var builder = new SqliteConnectionStringBuilder
        {
            DataSource = databasePath,
            Mode = SqliteOpenMode.ReadOnly,
            Cache = SqliteCacheMode.Private,
            Pooling = false,
            DefaultTimeout = 5
        };
        var connection = new SqliteConnection(builder.ToString());
        try
        {
            connection.Open();
            Execute(connection, null, "PRAGMA busy_timeout = 5000;");
            Execute(connection, null, "PRAGMA query_only = ON;");
            return connection;
        }
        catch
        {
            connection.Dispose();
            throw;
        }
    }

    private static bool HasApplicationSchema(SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "SELECT COUNT(*) FROM sqlite_schema WHERE name NOT LIKE 'sqlite_%';";
        return Convert.ToInt32(command.ExecuteScalar()) > 0;
    }

    private static int ReadUserVersion(SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "PRAGMA user_version;";
        return Convert.ToInt32(command.ExecuteScalar());
    }

    private static int ReadApplicationId(SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "PRAGMA application_id;";
        return Convert.ToInt32(command.ExecuteScalar());
    }

    private static string ReadIntegrity(SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "PRAGMA integrity_check;";
        return Convert.ToString(command.ExecuteScalar()) ?? "unknown";
    }

    private static void AssertIntegrity(SqliteConnection connection, string path, SqliteTransaction? transaction = null)
    {
        var result = ReadIntegrity(connection, transaction);
        if (!string.Equals(result, "ok", StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException($"SQLite integrity_check failed for '{path}': {result}");
    }

    private static void ValidateSchema(SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        RequireColumns(connection, transaction, "agent_heartbeats",
            "id", "client_id", "hostname", "remote_address", "payload_json", "received_at");
        RequireColumns(connection, transaction, "agent_latest",
            "client_id", "hostname", "remote_address", "payload_json", "received_at");
        if (!ColumnIsPrimaryKey(connection, transaction, "agent_heartbeats", "id"))
            throw new InvalidDataException("agent_heartbeats.id must be the primary key.");
        if (!ClientIdIsPrimaryKey(connection, transaction, "agent_latest"))
            throw new InvalidDataException("agent_latest.client_id must be the primary key.");
        RequireIndexDefinition(connection, transaction, "agent_heartbeats",
            "idx_agent_heartbeats_client_time", expectedUnique: false,
            "client_id", "received_at");
        RequireIndexDefinition(connection, transaction, "agent_heartbeats",
            "idx_agent_heartbeats_time", expectedUnique: false,
            "received_at");
    }

    private static void ValidateLegacyDashboardFingerprint(
        SqliteConnection connection, SqliteTransaction? transaction)
    {
        RequireColumns(connection, transaction, "agent_heartbeats",
            "id", "client_id", "hostname", "remote_address", "payload_json", "received_at");
        RequireColumns(connection, transaction, "agent_latest",
            "client_id", "hostname", "remote_address", "payload_json", "received_at");
    }

    private static void ValidateDashboardFingerprint(
        SqliteConnection connection, int version, string path)
    {
        if (version < 0 || version > CurrentSchemaVersion)
            throw new InvalidDataException($"SQLite database '{path}' has unsupported schema version {version}.");
        var applicationId = ReadApplicationId(connection);
        if (version == 0 && applicationId == 0)
        {
            ValidateLegacyDashboardFingerprint(connection, null);
            return;
        }
        if (version == CurrentSchemaVersion && applicationId == ApplicationId)
        {
            ValidateSchema(connection);
            return;
        }
        throw new InvalidDataException(
            $"SQLite database '{path}' is not a Dashboard database (application_id={applicationId}).");
    }

    private static void RequireApplicationId(int actual, int expected, string component)
    {
        if (actual != expected)
            throw new InvalidDataException(
                $"{component} SQLite application_id {actual} does not match expected {expected}.");
    }

    private static void RequireIndexDefinition(
        SqliteConnection connection, SqliteTransaction? transaction,
        string tableName, string indexName, bool expectedUnique,
        params string[] expectedColumns)
    {
        using (var command = connection.CreateCommand())
        {
            command.Transaction = transaction;
            command.CommandText = "SELECT name FROM pragma_index_info($index) ORDER BY seqno;";
            command.Parameters.AddWithValue("$index", indexName);
            using var reader = command.ExecuteReader();
            var actualColumns = new List<string>();
            while (reader.Read()) actualColumns.Add(reader.GetString(0));
            if (!actualColumns.SequenceEqual(expectedColumns, StringComparer.OrdinalIgnoreCase))
            {
                throw new InvalidDataException(
                    $"Required index '{indexName}' has unexpected columns or order.");
            }
        }

        using var uniqueness = connection.CreateCommand();
        uniqueness.Transaction = transaction;
        uniqueness.CommandText = """
            SELECT il."unique"
            FROM sqlite_schema AS schema, pragma_index_list(schema.tbl_name) AS il
            WHERE schema.type = 'index'
              AND schema.name = $index
              AND schema.tbl_name = $table
              AND il.name = $index;
            """;
        uniqueness.Parameters.AddWithValue("$index", indexName);
        uniqueness.Parameters.AddWithValue("$table", tableName);
        var actualUnique = uniqueness.ExecuteScalar();
        if (actualUnique is null || Convert.ToInt32(actualUnique) != (expectedUnique ? 1 : 0))
        {
            throw new InvalidDataException(
                $"Required index '{indexName}' has unexpected table or uniqueness.");
        }
    }

    private static void RequireColumns(SqliteConnection connection, SqliteTransaction? transaction,
        string tableName, params string[] requiredColumns)
    {
        if (!TableExists(connection, transaction, tableName))
            throw new InvalidDataException($"Required table '{tableName}' is missing.");
        var columns = ReadColumns(connection, transaction, tableName);
        var missing = requiredColumns.Where(column => !columns.ContainsKey(column)).ToArray();
        if (missing.Length > 0)
            throw new InvalidDataException($"Table '{tableName}' cannot be migrated; missing columns: {string.Join(", ", missing)}.");
    }

    private static bool ClientIdIsPrimaryKey(SqliteConnection connection, SqliteTransaction? transaction, string tableName) =>
        ColumnIsPrimaryKey(connection, transaction, tableName, "client_id");

    private static bool ColumnIsPrimaryKey(
        SqliteConnection connection, SqliteTransaction? transaction, string tableName, string columnName) =>
        ReadColumns(connection, transaction, tableName)
            .TryGetValue(columnName, out var primaryKeyOrder) && primaryKeyOrder > 0;

    private static Dictionary<string, int> ReadColumns(SqliteConnection connection, SqliteTransaction? transaction, string tableName)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = $"PRAGMA table_info({tableName});";
        using var reader = command.ExecuteReader();
        var columns = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        while (reader.Read()) columns[reader.GetString(1)] = reader.GetInt32(5);
        return columns;
    }

    private static bool TableExists(SqliteConnection connection, SqliteTransaction? transaction, string tableName)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "SELECT COUNT(*) FROM sqlite_schema WHERE type = 'table' AND name = $name;";
        command.Parameters.AddWithValue("$name", tableName);
        return Convert.ToInt32(command.ExecuteScalar()) > 0;
    }

    private static void Execute(SqliteConnection connection, SqliteTransaction? transaction, string sql)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = sql;
        command.ExecuteNonQuery();
    }

    private static void FinalizeStandaloneDatabase(SqliteConnection connection)
    {
        Execute(connection, null, "PRAGMA wal_checkpoint(TRUNCATE);");
        Execute(connection, null, "PRAGMA journal_mode = DELETE;");
    }

    private static void ValidateBackupHash(string backupPath)
    {
        var checksumPath = backupPath + ".sha256";
        if (!File.Exists(checksumPath))
            throw new InvalidDataException("SQLite backup checksum file is missing.");
        var expected = File.ReadAllText(checksumPath)
            .Split((char[]?)null, StringSplitOptions.RemoveEmptyEntries)
            .FirstOrDefault();
        if (expected is null || expected.Length != 64 || expected.Any(character => !Uri.IsHexDigit(character)))
            throw new InvalidDataException("SQLite backup checksum file is malformed.");
        var actual = HashFile(backupPath);
        if (!string.Equals(expected, actual, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("SQLite backup checksum validation failed.");
    }

    private static string HashFile(string path)
    {
        using var stream = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
    }

    private static void RollBackPreservedFiles(List<(string Current, string Preserved)> files)
    {
        List<Exception>? errors = null;
        for (var index = files.Count - 1; index >= 0; --index)
        {
            var (current, preserved) = files[index];
            try
            {
                if (File.Exists(preserved)) File.Move(preserved, current);
            }
            catch (Exception ex)
            {
                (errors ??= []).Add(ex);
            }
        }
        if (errors is not null)
            throw new AggregateException("SQLite restore rollback failed.", errors);
    }

    private static void DeleteSidecar(string databasePath, string suffix)
    {
        var path = databasePath + suffix;
        if (File.Exists(path)) File.Delete(path);
    }
}
