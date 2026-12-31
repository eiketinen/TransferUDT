using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using Microsoft.Data.Sqlite;

return DatabaseTool.Run(args);

static class DatabaseTool
{
    private const int DefaultMaximumSchemaVersion = 1;
    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
        WriteIndented = true
    };

    public static int Run(string[] args)
    {
        try
        {
            if (args.Length == 0) throw new UsageException(Usage);
            var command = args[0].ToLowerInvariant();
            var parsed = ParsedArguments.Parse(args.Skip(1).ToArray());
            var maximumVersion = parsed.MaximumSchemaVersion ?? DefaultMaximumSchemaVersion;
            if (maximumVersion < 0)
                throw new UsageException("--max-version must be zero or greater.");

            object result = command switch
            {
                "inspect" => InspectCommand(parsed, maximumVersion),
                "backup" => BackupCommand(parsed, maximumVersion),
                "verify-backup" => VerifyBackupCommand(parsed, maximumVersion),
                "restore" => RestoreCommand(parsed, maximumVersion),
                "fixture" => FixtureCommand(parsed, maximumVersion),
                "read-fixture" => ReadFixtureCommand(parsed, maximumVersion),
                "self-test-contracts" => SelfTestContractsCommand(parsed),
                "help" or "--help" or "-h" => new { usage = Usage },
                _ => throw new UsageException($"Unknown command '{args[0]}'.{Environment.NewLine}{Usage}")
            };

            Console.WriteLine(JsonSerializer.Serialize(result, JsonOptions));
            return result is ContractSelfTestReport selfTest && selfTest.Failed > 0 ? 1 : 0;
        }
        catch (UsageException ex)
        {
            Console.Error.WriteLine(JsonSerializer.Serialize(new
            {
                error = "usage",
                message = ex.Message
            }, JsonOptions));
            return 2;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine(JsonSerializer.Serialize(new
            {
                error = ex.GetType().Name,
                message = ex.Message
            }, JsonOptions));
            return 1;
        }
    }

    private static object InspectCommand(ParsedArguments parsed, int maximumVersion)
    {
        parsed.RequirePositionals(1, "inspect <database> [--max-version N]");
        var inspection = SqliteMaintenance.Inspect(parsed.Positionals[0], maximumVersion);
        return new
        {
            command = "inspect",
            inspection.Path,
            inspection.SizeBytes,
            inspection.Sha256,
            inspection.UserVersion,
            inspection.ApplicationId,
            inspection.Component,
            inspection.Integrity
        };
    }

    private static object BackupCommand(ParsedArguments parsed, int maximumVersion)
    {
        parsed.RequirePositionals(2, "backup <database> <backup> [--max-version N]");
        var result = SqliteMaintenance.Backup(
            parsed.Positionals[0], parsed.Positionals[1], maximumVersion);
        return new
        {
            command = "backup",
            result.SourcePath,
            result.BackupPath,
            result.ManifestPath,
            result.SizeBytes,
            result.Sha256,
            result.UserVersion,
            result.ApplicationId,
            result.Component,
            result.Integrity
        };
    }

    private static object RestoreCommand(ParsedArguments parsed, int maximumVersion)
    {
        parsed.RequirePositionals(2, "restore <backup> <database> [--max-version N]");
        var result = SqliteMaintenance.Restore(
            parsed.Positionals[0], parsed.Positionals[1], maximumVersion);
        return new
        {
            command = "restore",
            result.BackupPath,
            result.DatabasePath,
            result.PreservedPath,
            result.SizeBytes,
            result.Sha256,
            result.UserVersion,
            result.ApplicationId,
            result.Component,
            result.Integrity
        };
    }

    private static object VerifyBackupCommand(ParsedArguments parsed, int maximumVersion)
    {
        parsed.RequirePositionals(1, "verify-backup <backup> [--max-version N]");
        var result = SqliteMaintenance.VerifyBackup(parsed.Positionals[0], maximumVersion);
        return new
        {
            command = "verify-backup",
            result.Path,
            result.SizeBytes,
            result.Sha256,
            result.UserVersion,
            result.ApplicationId,
            result.Component,
            result.Integrity
        };
    }

    private static object FixtureCommand(ParsedArguments parsed, int maximumVersion)
    {
        parsed.RequirePositionals(2, "fixture <database> <value> [--max-version N]");
        var result = SqliteMaintenance.WriteFixture(
            parsed.Positionals[0], parsed.Positionals[1], maximumVersion);
        return new
        {
            command = "fixture",
            result.Path,
            result.Value,
            result.UpdatedAtUtc,
            result.UserVersion,
            result.ApplicationId,
            result.Component,
            result.Integrity
        };
    }

    private static object ReadFixtureCommand(ParsedArguments parsed, int maximumVersion)
    {
        parsed.RequirePositionals(1, "read-fixture <database> [--max-version N]");
        var result = SqliteMaintenance.ReadFixture(parsed.Positionals[0], maximumVersion);
        return new
        {
            command = "read-fixture",
            result.Path,
            result.Value,
            result.UpdatedAtUtc,
            result.UserVersion,
            result.ApplicationId,
            result.Component,
            result.Integrity
        };
    }

    private static object SelfTestContractsCommand(ParsedArguments parsed)
    {
        if (parsed.MaximumSchemaVersion is not null)
            throw new UsageException("self-test-contracts does not accept --max-version.");
        parsed.RequirePositionals(0, "self-test-contracts");
        return DatabaseContractSelfTest.Run();
    }

    private const string Usage = """
        TransferUDT.DatabaseTool commands:
          inspect <database> [--max-version N]
          backup <database> <backup> [--max-version N]
          verify-backup <backup> [--max-version N]
          restore <backup> <database> [--max-version N]
          fixture <database> <value> [--max-version N]
          read-fixture <database> [--max-version N]
          self-test-contracts
        """;
}

sealed class ParsedArguments
{
    private ParsedArguments(List<string> positionals, int? maximumSchemaVersion)
    {
        Positionals = positionals;
        MaximumSchemaVersion = maximumSchemaVersion;
    }

    public IReadOnlyList<string> Positionals { get; }
    public int? MaximumSchemaVersion { get; }

    public static ParsedArguments Parse(string[] args)
    {
        var positionals = new List<string>();
        int? maximumVersion = null;
        for (var index = 0; index < args.Length; index++)
        {
            var argument = args[index];
            if (string.Equals(argument, "--max-version", StringComparison.OrdinalIgnoreCase))
            {
                if (++index >= args.Length || !int.TryParse(args[index], out var parsedVersion))
                    throw new UsageException("--max-version requires an integer value.");
                maximumVersion = parsedVersion;
                continue;
            }

            if (argument.StartsWith("--max-version=", StringComparison.OrdinalIgnoreCase))
            {
                var raw = argument[(argument.IndexOf('=') + 1)..];
                if (!int.TryParse(raw, out var parsedVersion))
                    throw new UsageException("--max-version requires an integer value.");
                maximumVersion = parsedVersion;
                continue;
            }

            if (argument.StartsWith('-'))
                throw new UsageException($"Unknown option '{argument}'.");
            positionals.Add(argument);
        }
        return new ParsedArguments(positionals, maximumVersion);
    }

    public void RequirePositionals(int expected, string usage)
    {
        if (Positionals.Count != expected)
            throw new UsageException($"Expected: {usage}");
    }
}

sealed class UsageException : Exception
{
    public UsageException(string message) : base(message) { }
}

sealed record DatabaseInspection(
    string Path,
    long SizeBytes,
    string Sha256,
    int UserVersion,
    int ApplicationId,
    string Component,
    string Integrity);

sealed record DatabaseBackupResult(
    string SourcePath,
    string BackupPath,
    string ManifestPath,
    long SizeBytes,
    string Sha256,
    int UserVersion,
    int ApplicationId,
    string Component,
    string Integrity);

sealed record DatabaseRestoreResult(
    string BackupPath,
    string DatabasePath,
    string? PreservedPath,
    long SizeBytes,
    string Sha256,
    int UserVersion,
    int ApplicationId,
    string Component,
    string Integrity);

sealed record FixtureResult(
    string Path,
    string Value,
    string UpdatedAtUtc,
    int UserVersion,
    int ApplicationId,
    string Component,
    string Integrity);

sealed record DatabaseBackupManifest(
    int FormatVersion,
    string CreatedAtUtc,
    string SourceFileName,
    string DatabaseFileName,
    long SizeBytes,
    string Sha256,
    int UserVersion,
    int ApplicationId,
    string Component,
    string Integrity);

sealed record ContractSelfTestCaseResult(
    string Name,
    string Component,
    string Expectation,
    string Status,
    string Observation);

sealed record ContractSelfTestReport(
    string Command,
    string Status,
    int Total,
    int Passed,
    int Failed,
    IReadOnlyList<ContractSelfTestCaseResult> Cases);

static class DatabaseContractSelfTest
{
    private const int SchemaVersion = 1;

    private const string AgentV1Schema = """
        PRAGMA application_id = 1414873415;
        PRAGMA user_version = 1;
        CREATE TABLE chunks (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            filename TEXT NOT NULL,
            chunk_number INTEGER NOT NULL,
            total_chunk INTEGER,
            hash TEXT NOT NULL,
            file_path TEXT NOT NULL,
            file_size INTEGER,
            chunk_size INTEGER,
            status TEXT,
            retries INTEGER,
            transfer_id TEXT,
            created_at TEXT,
            chunk_offset INTEGER
        );
        CREATE TABLE processed_files (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            filename TEXT NOT NULL,
            file_path TEXT NOT NULL,
            status TEXT,
            processed_at TEXT,
            file_size INTEGER,
            last_write_time_ns INTEGER,
            content_hash TEXT
        );
        CREATE TABLE permanentlyFailedFiles (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            file_path TEXT NOT NULL,
            reason TEXT,
            timestamp TEXT
        );
        CREATE TABLE error_logs (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            error_message TEXT,
            error_code INTEGER,
            severity TEXT,
            stack_trace TEXT,
            created_at TEXT
        );
        CREATE UNIQUE INDEX idx_chunks_file_chunk ON chunks(file_path, chunk_number);
        CREATE INDEX idx_chunks_status_retries ON chunks(status, retries);
        CREATE INDEX idx_processed_files_filename ON processed_files(filename);
        CREATE INDEX idx_failed_files_filename ON permanentlyFailedFiles(file_path);
        """;

    private const string ServerV1Schema = """
        PRAGMA application_id = 1414878034;
        PRAGMA user_version = 1;
        CREATE TABLE chunks (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            client_address TEXT NOT NULL,
            filename TEXT NOT NULL,
            chunk_number INTEGER NOT NULL,
            total_chunk INTEGER,
            hash TEXT NOT NULL,
            file_path TEXT NOT NULL,
            status TEXT,
            retries INTEGER,
            transfer_id TEXT,
            chunk_offset INTEGER,
            chunk_size INTEGER,
            total_file_size INTEGER,
            created_at TEXT
        );
        CREATE TABLE reconstructed_files (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            client_address TEXT NOT NULL,
            filename TEXT NOT NULL,
            reconstructed_path TEXT NOT NULL,
            transfer_id TEXT,
            created_at TEXT
        );
        CREATE TABLE error_logs (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            error_message TEXT,
            error_code INTEGER,
            severity TEXT,
            stack_trace TEXT,
            created_at TEXT
        );
        CREATE UNIQUE INDEX idx_chunks_file_chunk
            ON chunks(client_address, filename, chunk_number);
        CREATE INDEX idx_chunks_status_retries ON chunks(status, retries);
        """;

    private const string DashboardV1Schema = """
        PRAGMA application_id = 1414874178;
        PRAGMA user_version = 1;
        CREATE TABLE agent_heartbeats (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            client_id TEXT NOT NULL,
            hostname TEXT NOT NULL,
            remote_address TEXT NOT NULL,
            payload_json TEXT NOT NULL,
            received_at TEXT NOT NULL
        );
        CREATE TABLE agent_latest (
            client_id TEXT PRIMARY KEY,
            hostname TEXT NOT NULL,
            remote_address TEXT NOT NULL,
            payload_json TEXT NOT NULL,
            received_at TEXT NOT NULL
        );
        CREATE INDEX idx_agent_heartbeats_client_time
            ON agent_heartbeats(client_id, received_at);
        CREATE INDEX idx_agent_heartbeats_time ON agent_heartbeats(received_at);
        """;

    private sealed record ContractCase(
        string Name,
        string Component,
        bool ExpectedAccepted,
        string Schema,
        string? Mutation = null);

    public static ContractSelfTestReport Run()
    {
        var cases = new[]
        {
            new ContractCase("agent-v1-complete-accepted", "agent", true, AgentV1Schema),
            new ContractCase("server-v1-complete-accepted", "server", true, ServerV1Schema),
            new ContractCase("dashboard-v1-complete-accepted", "dashboard", true, DashboardV1Schema),
            new ContractCase(
                "agent-v1-missing-column-rejected", "agent", false, AgentV1Schema,
                "ALTER TABLE processed_files DROP COLUMN content_hash;"),
            new ContractCase(
                "agent-v1-wrong-index-rejected", "agent", false, AgentV1Schema,
                "DROP INDEX idx_chunks_file_chunk; " +
                "CREATE INDEX idx_chunks_file_chunk ON chunks(filename, chunk_number);"),
            new ContractCase(
                "server-v1-missing-table-rejected", "server", false, ServerV1Schema,
                "DROP TABLE error_logs;"),
            new ContractCase(
                "server-v1-nonunique-index-rejected", "server", false, ServerV1Schema,
                "DROP INDEX idx_chunks_file_chunk; " +
                "CREATE INDEX idx_chunks_file_chunk ON chunks(client_address, filename, chunk_number);"),
            new ContractCase(
                "dashboard-v1-missing-index-rejected", "dashboard", false, DashboardV1Schema,
                "DROP INDEX idx_agent_heartbeats_time;"),
            new ContractCase(
                "dashboard-v1-missing-primary-key-rejected", "dashboard", false, DashboardV1Schema,
                "DROP TABLE agent_latest; " +
                "CREATE TABLE agent_latest (client_id TEXT NOT NULL, hostname TEXT NOT NULL, " +
                "remote_address TEXT NOT NULL, payload_json TEXT NOT NULL, received_at TEXT NOT NULL);"),
        };

        var workspace = Path.Combine(
            Path.GetTempPath(), "TransferUDT-DatabaseTool-contracts-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(workspace);
        var results = new List<ContractSelfTestCaseResult>(cases.Length);
        try
        {
            for (var index = 0; index < cases.Length; index++)
            {
                var testCase = cases[index];
                var databasePath = Path.Combine(workspace, $"case-{index + 1:D2}.db");
                results.Add(RunCase(testCase, databasePath));
            }
        }
        finally
        {
            if (Directory.Exists(workspace)) Directory.Delete(workspace, true);
        }

        var passed = results.Count(result => string.Equals(
            result.Status, "passed", StringComparison.Ordinal));
        var failed = results.Count - passed;
        return new ContractSelfTestReport(
            "self-test-contracts",
            failed == 0 ? "passed" : "failed",
            results.Count,
            passed,
            failed,
            results);
    }

    private static ContractSelfTestCaseResult RunCase(ContractCase testCase, string databasePath)
    {
        try
        {
            CreateFixture(databasePath, testCase.Schema, testCase.Mutation);
        }
        catch (Exception ex)
        {
            return Result(testCase, false, "fixture-error:" + ex.GetType().Name);
        }

        try
        {
            var inspection = SqliteMaintenance.Inspect(databasePath, SchemaVersion);
            var componentMatches = string.Equals(
                inspection.Component, testCase.Component, StringComparison.Ordinal);
            var accepted = componentMatches &&
                inspection.UserVersion == SchemaVersion &&
                string.Equals(inspection.Integrity, "ok", StringComparison.OrdinalIgnoreCase);
            return Result(testCase, accepted, accepted ? "accepted" : "identity-mismatch");
        }
        catch (InvalidDataException)
        {
            return Result(testCase, false, "rejected:InvalidDataException");
        }
        catch (Exception ex)
        {
            return Result(testCase, false, "inspection-error:" + ex.GetType().Name);
        }
    }

    private static ContractSelfTestCaseResult Result(
        ContractCase testCase, bool observedAccepted, string observation)
    {
        var passed = observedAccepted == testCase.ExpectedAccepted &&
            !observation.StartsWith("fixture-error:", StringComparison.Ordinal) &&
            !observation.StartsWith("inspection-error:", StringComparison.Ordinal) &&
            !string.Equals(observation, "identity-mismatch", StringComparison.Ordinal);
        return new ContractSelfTestCaseResult(
            testCase.Name,
            testCase.Component,
            testCase.ExpectedAccepted ? "accepted" : "rejected",
            passed ? "passed" : "failed",
            observation);
    }

    private static void CreateFixture(string path, string schema, string? mutation)
    {
        var builder = new SqliteConnectionStringBuilder
        {
            DataSource = path,
            Mode = SqliteOpenMode.ReadWriteCreate,
            Pooling = false
        };
        using var connection = new SqliteConnection(builder.ToString());
        connection.Open();
        using var transaction = connection.BeginTransaction(deferred: false);
        Execute(connection, transaction, schema);
        if (!string.IsNullOrWhiteSpace(mutation)) Execute(connection, transaction, mutation);
        transaction.Commit();
    }

    private static void Execute(
        SqliteConnection connection, SqliteTransaction transaction, string sql)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = sql;
        command.ExecuteNonQuery();
    }
}

static class SqliteMaintenance
{
    private const int CurrentSchemaVersion = 1;
    private const int BackupManifestFormatVersion = 2;
    private const int AgentApplicationId = 0x54554147; // TUAG
    private const int ServerApplicationId = 0x54555352; // TUSR
    private const int DashboardApplicationId = 0x54554442; // TUDB
    private const int DrillApplicationId = 0x54554452; // TUDR
    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
        PropertyNameCaseInsensitive = true,
        WriteIndented = true
    };

    public static DatabaseInspection Inspect(string databasePath, int maximumVersion)
    {
        var fullPath = ExistingFile(databasePath, "SQLite database");
        using var connection = OpenReadOnly(fullPath);
        var integrity = ReadIntegrity(connection);
        AssertIntegrity(integrity, fullPath);
        var userVersion = ReadUserVersion(connection);
        AssertSupportedVersion(userVersion, maximumVersion, fullPath);
        var identity = ResolveIdentity(connection, userVersion, fullPath);
        connection.Close();
        return new DatabaseInspection(
            fullPath,
            new FileInfo(fullPath).Length,
            ComputeSha256(fullPath),
            userVersion,
            identity.ApplicationId,
            identity.Component,
            integrity);
    }

    public static DatabaseBackupResult Backup(
        string databasePath, string backupPath, int maximumVersion)
    {
        var sourcePath = ExistingFile(databasePath, "SQLite database");
        var destinationPath = AbsolutePath(backupPath);
        AssertDifferentPaths(sourcePath, destinationPath, "Source database and backup");
        var manifestPath = destinationPath + ".manifest.json";
        if (File.Exists(destinationPath) || File.Exists(manifestPath))
            throw new IOException($"Backup destination already exists: '{destinationPath}'.");
        Directory.CreateDirectory(ParentDirectory(destinationPath));

        var sourceInspection = Inspect(sourcePath, maximumVersion);
        var temporaryPath = destinationPath + ".partial-" + Guid.NewGuid().ToString("N");
        try
        {
            using (var source = OpenReadOnly(sourcePath))
            using (var destination = OpenWritable(temporaryPath))
            {
                source.BackupDatabase(destination);
                Execute(destination, "PRAGMA wal_checkpoint(TRUNCATE);");
                Execute(destination, "PRAGMA journal_mode = DELETE;");
                Execute(destination, "PRAGMA synchronous = FULL;");
            }

            var backupInspection = Inspect(temporaryPath, maximumVersion);
            AssertSameIdentity(sourceInspection, backupInspection,
                "Logical backup changed SQLite version or component identity.");

            File.Move(temporaryPath, destinationPath, false);
            var placedInspection = Inspect(destinationPath, maximumVersion);
            var manifest = new DatabaseBackupManifest(
                BackupManifestFormatVersion,
                DateTimeOffset.UtcNow.ToString("O"),
                Path.GetFileName(sourcePath),
                Path.GetFileName(destinationPath),
                placedInspection.SizeBytes,
                placedInspection.Sha256,
                placedInspection.UserVersion,
                placedInspection.ApplicationId,
                placedInspection.Component,
                placedInspection.Integrity);
            WriteJsonAtomically(manifestPath, manifest);
            return new DatabaseBackupResult(
                sourcePath,
                destinationPath,
                manifestPath,
                placedInspection.SizeBytes,
                placedInspection.Sha256,
                placedInspection.UserVersion,
                placedInspection.ApplicationId,
                placedInspection.Component,
                placedInspection.Integrity);
        }
        catch
        {
            DeleteIfExists(temporaryPath);
            DeleteSidecars(temporaryPath);
            if (File.Exists(destinationPath) && !File.Exists(manifestPath))
                File.Delete(destinationPath);
            throw;
        }
    }

    public static DatabaseRestoreResult Restore(
        string backupPath, string databasePath, int maximumVersion)
    {
        var sourcePath = ExistingFile(backupPath, "SQLite backup");
        var destinationPath = AbsolutePath(databasePath);
        AssertDifferentPaths(sourcePath, destinationPath, "Backup and restore destination");
        var sourceInspection = VerifyBackup(sourcePath, maximumVersion);

        Directory.CreateDirectory(ParentDirectory(destinationPath));
        if (File.Exists(destinationPath) &&
            TryResolveExistingIdentity(destinationPath, maximumVersion) is { } destinationIdentity &&
            !string.Equals(destinationIdentity.Component, sourceInspection.Component,
                StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidDataException(
                $"Cross-component restore is not allowed: backup is '{sourceInspection.Component}', " +
                $"destination is '{destinationIdentity.Component}'.");
        }
        AssertNoSidecars(destinationPath);
        var temporaryPath = destinationPath + ".restore-" + Guid.NewGuid().ToString("N") + ".tmp";
        string? preservedPath = null;
        var placed = false;
        try
        {
            using (var source = OpenReadOnly(sourcePath))
            using (var destination = OpenWritable(temporaryPath))
            {
                source.BackupDatabase(destination);
                Execute(destination, "PRAGMA wal_checkpoint(TRUNCATE);");
                Execute(destination, "PRAGMA journal_mode = DELETE;");
                Execute(destination, "PRAGMA synchronous = FULL;");
            }

            var stagedInspection = Inspect(temporaryPath, maximumVersion);
            AssertSameIdentity(sourceInspection, stagedInspection,
                "Restored staging database changed SQLite version or component identity.");

            if (File.Exists(destinationPath))
            {
                preservedPath = destinationPath + ".pre-restore-" +
                    DateTimeOffset.UtcNow.ToString("yyyyMMddTHHmmssfffZ") + "." +
                    Guid.NewGuid().ToString("N");
                File.Replace(temporaryPath, destinationPath, preservedPath, true);
            }
            else
            {
                File.Move(temporaryPath, destinationPath, false);
            }
            placed = true;

            var restoredInspection = Inspect(destinationPath, maximumVersion);
            AssertSameIdentity(sourceInspection, restoredInspection,
                "Restored database has an unexpected SQLite version or component identity.");
            return new DatabaseRestoreResult(
                sourcePath,
                destinationPath,
                preservedPath,
                restoredInspection.SizeBytes,
                restoredInspection.Sha256,
                restoredInspection.UserVersion,
                restoredInspection.ApplicationId,
                restoredInspection.Component,
                restoredInspection.Integrity);
        }
        catch
        {
            if (placed)
            {
                if (preservedPath is not null && File.Exists(preservedPath))
                {
                    var rejectedPath = destinationPath + ".rejected-" + Guid.NewGuid().ToString("N");
                    if (File.Exists(destinationPath)) File.Move(destinationPath, rejectedPath, false);
                    File.Move(preservedPath, destinationPath, false);
                }
                else
                {
                    DeleteIfExists(destinationPath);
                }
            }
            throw;
        }
        finally
        {
            DeleteIfExists(temporaryPath);
            DeleteSidecars(temporaryPath);
        }
    }

    public static DatabaseInspection VerifyBackup(string backupPath, int maximumVersion)
    {
        var sourcePath = ExistingFile(backupPath, "SQLite backup");
        var manifestPath = ExistingFile(sourcePath + ".manifest.json", "backup manifest");
        var manifest = ReadManifest(manifestPath);
        ValidateManifest(manifest, sourcePath, maximumVersion);
        var inspection = Inspect(sourcePath, maximumVersion);
        if (!FixedTimeEquals(inspection.Sha256, manifest.Sha256))
            throw new InvalidDataException("SQLite backup SHA-256 does not match its manifest.");
        if (inspection.SizeBytes != manifest.SizeBytes ||
            inspection.UserVersion != manifest.UserVersion ||
            inspection.ApplicationId != manifest.ApplicationId ||
            !string.Equals(inspection.Component, manifest.Component,
                StringComparison.OrdinalIgnoreCase) ||
            !string.Equals(inspection.Integrity, manifest.Integrity, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("SQLite backup metadata does not match its manifest.");
        return inspection;
    }

    public static FixtureResult WriteFixture(
        string databasePath, string value, int maximumVersion)
    {
        if (maximumVersion < 1)
            throw new ArgumentOutOfRangeException(
                nameof(maximumVersion), "Fixture requires --max-version 1 or greater.");
        if (value.Length > 4096)
            throw new ArgumentOutOfRangeException(nameof(value), "Fixture value is limited to 4096 characters.");
        var fullPath = AbsolutePath(databasePath);
        Directory.CreateDirectory(ParentDirectory(fullPath));
        using (var connection = OpenWritable(fullPath))
        {
            using var transaction = connection.BeginTransaction(deferred: false);
            var existingVersion = ReadUserVersion(connection, transaction);
            AssertSupportedVersion(existingVersion, maximumVersion, fullPath);
            var existingApplicationId = ReadApplicationId(connection, transaction);
            var foreignTableCount = ReadScalarInt(connection, """
                SELECT COUNT(*)
                FROM sqlite_schema
                WHERE type = 'table'
                  AND name NOT LIKE 'sqlite_%'
                  AND name <> 'drill_state';
                """, transaction);
            var fixtureTableCount = ReadScalarInt(connection, """
                SELECT COUNT(*)
                FROM sqlite_schema
                WHERE type = 'table' AND name = 'drill_state';
                """, transaction);
            if (foreignTableCount != 0 || (existingVersion != 0 && fixtureTableCount != 1))
                throw new InvalidDataException(
                    "Fixture command is restricted to an empty database or a DatabaseTool-owned drill fixture.");
            if (fixtureTableCount == 0 && existingApplicationId != 0)
                throw new InvalidDataException("Empty fixture database has an unexpected application_id.");
            if (fixtureTableCount == 1)
            {
                var existingIdentity = ResolveIdentity(
                    connection, existingVersion, fullPath, transaction);
                if (!string.Equals(existingIdentity.Component, "drill", StringComparison.Ordinal))
                    throw new InvalidDataException("Fixture database belongs to another component.");
            }
            Execute(connection, transaction, """
                CREATE TABLE IF NOT EXISTS drill_state (
                    id INTEGER PRIMARY KEY CHECK (id = 1),
                    value TEXT NOT NULL,
                    updated_at_utc TEXT NOT NULL
                );
                """);
            var updatedAt = DateTimeOffset.UtcNow.ToString("O");
            using var command = connection.CreateCommand();
            command.Transaction = transaction;
            command.CommandText = """
                INSERT INTO drill_state(id, value, updated_at_utc)
                VALUES (1, $value, $updated)
                ON CONFLICT(id) DO UPDATE SET
                    value = excluded.value,
                    updated_at_utc = excluded.updated_at_utc;
                """;
            command.Parameters.AddWithValue("$value", value);
            command.Parameters.AddWithValue("$updated", updatedAt);
            command.ExecuteNonQuery();
            if (existingVersion == 0)
                Execute(connection, transaction, "PRAGMA user_version = 1;");
            Execute(connection, transaction, $"PRAGMA application_id = {DrillApplicationId};");
            var effectiveVersion = existingVersion == 0 ? 1 : existingVersion;
            var identity = ResolveIdentity(connection, effectiveVersion, fullPath, transaction);
            if (!string.Equals(identity.Component, "drill", StringComparison.Ordinal) ||
                identity.ApplicationId != DrillApplicationId)
                throw new InvalidDataException("Fixture identity validation failed.");
            transaction.Commit();
            Execute(connection, "PRAGMA wal_checkpoint(TRUNCATE);");
        }
        return ReadFixture(fullPath, maximumVersion);
    }

    public static FixtureResult ReadFixture(string databasePath, int maximumVersion)
    {
        var inspection = Inspect(databasePath, maximumVersion);
        if (!string.Equals(inspection.Component, "drill", StringComparison.Ordinal))
            throw new InvalidDataException("Database is not a DatabaseTool drill fixture.");
        using var connection = OpenReadOnly(inspection.Path);
        using var command = connection.CreateCommand();
        command.CommandText = "SELECT value, updated_at_utc FROM drill_state WHERE id = 1;";
        using var reader = command.ExecuteReader();
        if (!reader.Read())
            throw new InvalidDataException("The database does not contain drill fixture row id=1.");
        var value = reader.GetString(0);
        var updatedAt = reader.GetString(1);
        if (reader.Read())
            throw new InvalidDataException("The database contains more than one drill fixture row.");
        return new FixtureResult(
            inspection.Path, value, updatedAt, inspection.UserVersion,
            inspection.ApplicationId, inspection.Component, inspection.Integrity);
    }

    private static DatabaseBackupManifest ReadManifest(string path)
    {
        try
        {
            var manifest = JsonSerializer.Deserialize<DatabaseBackupManifest>(
                File.ReadAllText(path, Encoding.UTF8), JsonOptions);
            return manifest ?? throw new InvalidDataException("Backup manifest is empty.");
        }
        catch (JsonException ex)
        {
            throw new InvalidDataException("Backup manifest is not valid JSON.", ex);
        }
    }

    private static void ValidateManifest(
        DatabaseBackupManifest manifest, string backupPath, int maximumVersion)
    {
        if (manifest.FormatVersion != BackupManifestFormatVersion)
            throw new InvalidDataException(
                $"Unsupported backup manifest format {manifest.FormatVersion}.");
        if (string.IsNullOrWhiteSpace(manifest.SourceFileName) ||
            string.IsNullOrWhiteSpace(manifest.DatabaseFileName))
            throw new InvalidDataException("Backup manifest contains an invalid filename.");
        if (!string.Equals(manifest.DatabaseFileName, Path.GetFileName(backupPath),
                StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("Backup filename does not match its manifest.");
        if (manifest.SizeBytes < 1)
            throw new InvalidDataException("Backup manifest contains an invalid file size.");
        if (string.IsNullOrWhiteSpace(manifest.Sha256) || manifest.Sha256.Length != 64 ||
            manifest.Sha256.Any(character => !Uri.IsHexDigit(character)))
            throw new InvalidDataException("Backup manifest contains an invalid SHA-256 value.");
        if (string.IsNullOrWhiteSpace(manifest.Integrity) ||
            !string.Equals(manifest.Integrity, "ok", StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException("Backup manifest does not record a successful integrity_check.");
        AssertSupportedVersion(manifest.UserVersion, maximumVersion, backupPath);
        if (!TryGetApplicationId(manifest.Component, out var expectedApplicationId))
            throw new InvalidDataException("Backup manifest contains an unknown component.");
        if ((manifest.UserVersion == 0 && manifest.ApplicationId != 0) ||
            (manifest.UserVersion > 0 && manifest.ApplicationId != expectedApplicationId))
            throw new InvalidDataException(
                "Backup manifest application_id does not match its component.");
    }

    private static SqliteConnection OpenReadOnly(string path)
    {
        var builder = new SqliteConnectionStringBuilder
        {
            DataSource = path,
            Mode = SqliteOpenMode.ReadOnly,
            Pooling = false,
            DefaultTimeout = 5
        };
        var connection = new SqliteConnection(builder.ToString());
        try
        {
            connection.Open();
            Execute(connection, "PRAGMA busy_timeout = 5000;");
            Execute(connection, "PRAGMA query_only = ON;");
            return connection;
        }
        catch
        {
            connection.Dispose();
            throw;
        }
    }

    private static SqliteConnection OpenWritable(string path)
    {
        var builder = new SqliteConnectionStringBuilder
        {
            DataSource = path,
            Mode = SqliteOpenMode.ReadWriteCreate,
            Pooling = false,
            DefaultTimeout = 5
        };
        var connection = new SqliteConnection(builder.ToString());
        try
        {
            connection.Open();
            Execute(connection, "PRAGMA busy_timeout = 5000;");
            Execute(connection, "PRAGMA synchronous = FULL;");
            return connection;
        }
        catch
        {
            connection.Dispose();
            throw;
        }
    }

    private static string ReadIntegrity(SqliteConnection connection)
    {
        using var command = connection.CreateCommand();
        command.CommandText = "PRAGMA integrity_check;";
        using var reader = command.ExecuteReader();
        var results = new List<string>();
        while (reader.Read()) results.Add(reader.GetString(0));
        return results.Count == 1 ? results[0] : string.Join("; ", results);
    }

    private static int ReadUserVersion(
        SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "PRAGMA user_version;";
        return Convert.ToInt32(command.ExecuteScalar());
    }

    private static int ReadApplicationId(
        SqliteConnection connection, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = "PRAGMA application_id;";
        return Convert.ToInt32(command.ExecuteScalar());
    }

    private static int ReadScalarInt(
        SqliteConnection connection, string sql, SqliteTransaction? transaction = null)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = sql;
        return Convert.ToInt32(command.ExecuteScalar());
    }

    private sealed record DatabaseIdentity(int ApplicationId, string Component);

    private static DatabaseIdentity ResolveIdentity(
        SqliteConnection connection, int userVersion, string path,
        SqliteTransaction? transaction = null)
    {
        var applicationId = ReadApplicationId(connection, transaction);
        if (applicationId == 0)
        {
            if (userVersion != 0)
                throw new InvalidDataException(
                    $"SQLite database '{path}' has user_version {userVersion} but no stable application_id.");
            var candidates = new[] { "agent", "server", "dashboard", "drill" }
                .Where(component => MatchesFingerprint(connection, transaction, component))
                .ToArray();
            if (candidates.Length != 1)
                throw new InvalidDataException(
                    $"SQLite database '{path}' has legacy application_id=0 and its component " +
                    "fingerprint is unknown or ambiguous.");
            return new DatabaseIdentity(0, candidates[0]);
        }

        if (userVersion == 0)
            throw new InvalidDataException(
                $"SQLite database '{path}' has application_id {applicationId} with legacy user_version=0.");
        if (userVersion != CurrentSchemaVersion)
            throw new InvalidDataException(
                $"SQLite database '{path}' has no known full contract for user_version {userVersion}.");
        var component = applicationId switch
        {
            AgentApplicationId => "agent",
            ServerApplicationId => "server",
            DashboardApplicationId => "dashboard",
            DrillApplicationId => "drill",
            _ => throw new InvalidDataException(
                $"SQLite database '{path}' has unknown application_id {applicationId}.")
        };
        ValidateCurrentContract(connection, transaction, component, path);
        return new DatabaseIdentity(applicationId, component);
    }

    private static bool MatchesFingerprint(
        SqliteConnection connection, SqliteTransaction? transaction, string component)
    {
        try
        {
            ValidateLegacyFingerprint(connection, transaction, component, "legacy SQLite database");
            return true;
        }
        catch (InvalidDataException)
        {
            return false;
        }
    }

    private static void ValidateLegacyFingerprint(
        SqliteConnection connection, SqliteTransaction? transaction,
        string component, string path)
    {
        switch (component)
        {
            case "agent":
                RequireFingerprintColumns(connection, transaction, path, "chunks",
                    "filename", "chunk_number", "hash", "file_path");
                RequireFingerprintColumns(connection, transaction, path, "processed_files",
                    "filename", "file_path", "status");
                if (ColumnExists(connection, transaction, "chunks", "client_address"))
                    throw new InvalidDataException($"SQLite database '{path}' is not an Agent database.");
                break;
            case "server":
                RequireFingerprintColumns(connection, transaction, path, "chunks",
                    "client_address", "filename", "chunk_number", "hash", "file_path");
                RequireFingerprintColumns(connection, transaction, path, "reconstructed_files",
                    "client_address", "filename", "reconstructed_path");
                break;
            case "dashboard":
                RequireFingerprintColumns(connection, transaction, path, "agent_heartbeats",
                    "client_id", "hostname", "remote_address", "payload_json", "received_at");
                RequireFingerprintColumns(connection, transaction, path, "agent_latest",
                    "client_id", "hostname", "remote_address", "payload_json", "received_at");
                break;
            case "drill":
                RequireFingerprintColumns(connection, transaction, path, "drill_state",
                    "id", "value", "updated_at_utc");
                RequireNoForeignDrillTables(connection, transaction, path);
                break;
            default:
                throw new InvalidDataException($"Unknown SQLite component '{component}'.");
        }
    }

    private static void ValidateCurrentContract(
        SqliteConnection connection, SqliteTransaction? transaction,
        string component, string path)
    {
        switch (component)
        {
            case "agent":
                RequireFingerprintColumns(connection, transaction, path, "chunks",
                    "id", "filename", "chunk_number", "total_chunk", "hash",
                    "file_path", "file_size", "chunk_size", "status", "retries",
                    "transfer_id", "created_at", "chunk_offset");
                RequireFingerprintColumns(connection, transaction, path, "processed_files",
                    "id", "filename", "file_path", "status", "processed_at",
                    "file_size", "last_write_time_ns", "content_hash");
                RequireFingerprintColumns(connection, transaction, path, "permanentlyFailedFiles",
                    "id", "file_path", "reason", "timestamp");
                RequireFingerprintColumns(connection, transaction, path, "error_logs",
                    "id", "error_message", "error_code", "severity", "stack_trace",
                    "created_at");
                RequirePrimaryKey(connection, transaction, path, "chunks", "id");
                RequirePrimaryKey(connection, transaction, path, "processed_files", "id");
                RequirePrimaryKey(connection, transaction, path, "permanentlyFailedFiles", "id");
                RequirePrimaryKey(connection, transaction, path, "error_logs", "id");
                RequireIndexDefinition(connection, transaction, path, "chunks",
                    "idx_chunks_file_chunk", expectedUnique: true, "file_path", "chunk_number");
                RequireIndexDefinition(connection, transaction, path, "chunks",
                    "idx_chunks_status_retries", expectedUnique: false, "status", "retries");
                RequireIndexDefinition(connection, transaction, path, "processed_files",
                    "idx_processed_files_filename", expectedUnique: false, "filename");
                RequireIndexDefinition(connection, transaction, path, "permanentlyFailedFiles",
                    "idx_failed_files_filename", expectedUnique: false, "file_path");
                break;
            case "server":
                RequireFingerprintColumns(connection, transaction, path, "chunks",
                    "id", "client_address", "filename", "chunk_number", "total_chunk",
                    "hash", "file_path", "status", "retries", "transfer_id",
                    "chunk_offset", "chunk_size", "total_file_size", "created_at");
                RequireFingerprintColumns(connection, transaction, path, "reconstructed_files",
                    "id", "client_address", "filename", "reconstructed_path",
                    "transfer_id", "created_at");
                RequireFingerprintColumns(connection, transaction, path, "error_logs",
                    "id", "error_message", "error_code", "severity", "stack_trace",
                    "created_at");
                RequirePrimaryKey(connection, transaction, path, "chunks", "id");
                RequirePrimaryKey(connection, transaction, path, "reconstructed_files", "id");
                RequirePrimaryKey(connection, transaction, path, "error_logs", "id");
                RequireIndexDefinition(connection, transaction, path, "chunks",
                    "idx_chunks_file_chunk", expectedUnique: true,
                    "client_address", "filename", "chunk_number");
                RequireIndexDefinition(connection, transaction, path, "chunks",
                    "idx_chunks_status_retries", expectedUnique: false, "status", "retries");
                break;
            case "dashboard":
                RequireFingerprintColumns(connection, transaction, path, "agent_heartbeats",
                    "id", "client_id", "hostname", "remote_address", "payload_json",
                    "received_at");
                RequireFingerprintColumns(connection, transaction, path, "agent_latest",
                    "client_id", "hostname", "remote_address", "payload_json", "received_at");
                RequirePrimaryKey(connection, transaction, path, "agent_heartbeats", "id");
                RequirePrimaryKey(connection, transaction, path, "agent_latest", "client_id");
                RequireIndexDefinition(connection, transaction, path, "agent_heartbeats",
                    "idx_agent_heartbeats_client_time", expectedUnique: false,
                    "client_id", "received_at");
                RequireIndexDefinition(connection, transaction, path, "agent_heartbeats",
                    "idx_agent_heartbeats_time", expectedUnique: false, "received_at");
                break;
            case "drill":
                RequireFingerprintColumns(connection, transaction, path, "drill_state",
                    "id", "value", "updated_at_utc");
                RequirePrimaryKey(connection, transaction, path, "drill_state", "id");
                RequireNoForeignDrillTables(connection, transaction, path);
                break;
            default:
                throw new InvalidDataException($"Unknown SQLite component '{component}'.");
        }
    }

    private static void RequireNoForeignDrillTables(
        SqliteConnection connection, SqliteTransaction? transaction, string path)
    {
        var count = ReadScalarInt(connection, """
            SELECT COUNT(*)
            FROM sqlite_schema
            WHERE type = 'table'
              AND name NOT LIKE 'sqlite_%'
              AND name <> 'drill_state';
            """, transaction);
        if (count != 0)
            throw new InvalidDataException(
                $"SQLite database '{path}' contains tables outside the Drill contract.");
    }

    private static void RequirePrimaryKey(
        SqliteConnection connection, SqliteTransaction? transaction, string path,
        string tableName, params string[] expectedColumns)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = $"PRAGMA table_info({tableName});";
        using var reader = command.ExecuteReader();
        var actualColumns = new List<(int Order, string Name)>();
        while (reader.Read())
        {
            var order = reader.GetInt32(5);
            if (order > 0) actualColumns.Add((order, reader.GetString(1)));
        }
        var actual = actualColumns.OrderBy(column => column.Order)
            .Select(column => column.Name);
        if (!actual.SequenceEqual(expectedColumns, StringComparer.OrdinalIgnoreCase))
            throw new InvalidDataException(
                $"SQLite database '{path}' table '{tableName}' has an unexpected primary key.");
    }

    private static void RequireIndexDefinition(
        SqliteConnection connection, SqliteTransaction? transaction, string path,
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
                throw new InvalidDataException(
                    $"SQLite database '{path}' index '{indexName}' has unexpected columns or order.");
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
            throw new InvalidDataException(
                $"SQLite database '{path}' index '{indexName}' has unexpected table or uniqueness.");
    }

    private static void RequireFingerprintColumns(
        SqliteConnection connection, SqliteTransaction? transaction, string path,
        string tableName, params string[] requiredColumns)
    {
        if (!TableExists(connection, transaction, tableName))
            throw new InvalidDataException(
                $"SQLite database '{path}' is missing component table '{tableName}'.");
        var columns = ReadColumns(connection, transaction, tableName);
        var missing = requiredColumns.Where(column => !columns.Contains(column)).ToArray();
        if (missing.Length > 0)
            throw new InvalidDataException(
                $"SQLite database '{path}' table '{tableName}' is missing: {string.Join(", ", missing)}.");
    }

    private static bool TableExists(
        SqliteConnection connection, SqliteTransaction? transaction, string tableName)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText =
            "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name=$name;";
        command.Parameters.AddWithValue("$name", tableName);
        return Convert.ToInt32(command.ExecuteScalar()) == 1;
    }

    private static bool ColumnExists(
        SqliteConnection connection, SqliteTransaction? transaction,
        string tableName, string columnName) =>
        ReadColumns(connection, transaction, tableName).Contains(columnName);

    private static HashSet<string> ReadColumns(
        SqliteConnection connection, SqliteTransaction? transaction, string tableName)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = $"PRAGMA table_info({tableName});";
        using var reader = command.ExecuteReader();
        var columns = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        while (reader.Read()) columns.Add(reader.GetString(1));
        return columns;
    }

    private static bool TryGetApplicationId(string? component, out int applicationId)
    {
        applicationId = component?.ToLowerInvariant() switch
        {
            "agent" => AgentApplicationId,
            "server" => ServerApplicationId,
            "dashboard" => DashboardApplicationId,
            "drill" => DrillApplicationId,
            _ => 0
        };
        return applicationId != 0;
    }

    private static DatabaseIdentity? TryResolveExistingIdentity(
        string path, int maximumVersion)
    {
        try
        {
            using var connection = OpenReadOnly(path);
            var version = ReadUserVersion(connection);
            AssertSupportedVersion(version, maximumVersion, path);
            return ResolveIdentity(connection, version, path);
        }
        catch (SqliteException)
        {
            return null;
        }
    }

    private static void AssertSameIdentity(
        DatabaseInspection expected, DatabaseInspection actual, string message)
    {
        if (expected.UserVersion != actual.UserVersion ||
            expected.ApplicationId != actual.ApplicationId ||
            !string.Equals(expected.Component, actual.Component,
                StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException(message);
    }

    private static void AssertIntegrity(string result, string path)
    {
        if (!string.Equals(result, "ok", StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException(
                $"SQLite integrity_check failed for '{path}': {result}");
    }

    private static void AssertSupportedVersion(int version, int maximumVersion, string path)
    {
        if (version < 0)
            throw new InvalidDataException(
                $"SQLite database '{path}' has an invalid negative user_version {version}.");
        if (version > maximumVersion)
            throw new InvalidDataException(
                $"SQLite database '{path}' has user_version {version}; maximum supported is {maximumVersion}.");
    }

    private static void AssertNoSidecars(string databasePath)
    {
        var sidecars = new[] { databasePath + "-wal", databasePath + "-shm", databasePath + "-journal" }
            .Where(File.Exists)
            .ToArray();
        if (sidecars.Length > 0)
            throw new IOException(
                "Restore destination has SQLite sidecar files. Stop the owning process and checkpoint " +
                $"the database before retrying: {string.Join(", ", sidecars)}");
    }

    private static void AssertDifferentPaths(string left, string right, string label)
    {
        if (string.Equals(AbsolutePath(left), AbsolutePath(right), StringComparison.OrdinalIgnoreCase))
            throw new ArgumentException($"{label} paths must be different.");
    }

    private static bool FixedTimeEquals(string leftHex, string rightHex)
    {
        try
        {
            return CryptographicOperations.FixedTimeEquals(
                Convert.FromHexString(leftHex), Convert.FromHexString(rightHex));
        }
        catch (FormatException)
        {
            return false;
        }
    }

    private static string ComputeSha256(string path)
    {
        using var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read);
        return Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
    }

    private static string ExistingFile(string path, string description)
    {
        var fullPath = AbsolutePath(path);
        if (!File.Exists(fullPath))
            throw new FileNotFoundException($"{description} was not found.", fullPath);
        return fullPath;
    }

    private static string AbsolutePath(string path)
    {
        if (string.IsNullOrWhiteSpace(path)) throw new ArgumentException("Path cannot be empty.");
        return Path.GetFullPath(path);
    }

    private static string ParentDirectory(string path) =>
        Path.GetDirectoryName(path) ?? throw new InvalidOperationException("Path has no parent directory.");

    private static void Execute(SqliteConnection connection, string sql) =>
        Execute(connection, null, sql);

    private static void Execute(
        SqliteConnection connection, SqliteTransaction? transaction, string sql)
    {
        using var command = connection.CreateCommand();
        command.Transaction = transaction;
        command.CommandText = sql;
        command.ExecuteNonQuery();
    }

    private static void WriteJsonAtomically<T>(string path, T value)
    {
        var temporaryPath = path + ".partial-" + Guid.NewGuid().ToString("N");
        try
        {
            File.WriteAllText(
                temporaryPath,
                JsonSerializer.Serialize(value, JsonOptions) + Environment.NewLine,
                new UTF8Encoding(false));
            File.Move(temporaryPath, path, false);
        }
        finally
        {
            DeleteIfExists(temporaryPath);
        }
    }

    private static void DeleteSidecars(string databasePath)
    {
        DeleteIfExists(databasePath + "-wal");
        DeleteIfExists(databasePath + "-shm");
        DeleteIfExists(databasePath + "-journal");
    }

    private static void DeleteIfExists(string path)
    {
        if (File.Exists(path)) File.Delete(path);
    }
}
