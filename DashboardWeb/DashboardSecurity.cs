using System.Collections.Concurrent;
using System.Net;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using System.Threading.RateLimiting;
using Microsoft.AspNetCore.HttpOverrides;
using Microsoft.Data.Sqlite;

sealed class SessionStore(DashboardSettings settings, TimeProvider timeProvider)
{
    private readonly ConcurrentDictionary<string, DateTimeOffset> _tokens = new();
    private readonly object _gate = new();

    public bool TryCreate(out string token)
    {
        lock (_gate)
        {
            CleanupExpired();
            token = "";
            if (_tokens.Count >= settings.MaxSessions) return false;

            for (var attempt = 0; attempt < 3; ++attempt)
            {
                token = Convert.ToHexString(RandomNumberGenerator.GetBytes(32)).ToLowerInvariant();
                if (_tokens.TryAdd(token, timeProvider.GetUtcNow().AddHours(settings.SessionLifetimeHours)))
                {
                    return true;
                }
            }
            token = "";
            return false;
        }
    }

    public bool IsAuthenticated(string? token)
    {
        if (string.IsNullOrWhiteSpace(token)) return false;
        if (!_tokens.TryGetValue(token, out var expiresAt)) return false;
        if (expiresAt >= timeProvider.GetUtcNow()) return true;
        _tokens.TryRemove(token, out _);
        return false;
    }

    public void Remove(string? token)
    {
        if (string.IsNullOrWhiteSpace(token)) return;
        lock (_gate) _tokens.TryRemove(token, out _);
    }

    public int ActiveCount
    {
        get
        {
            lock (_gate)
            {
                CleanupExpired();
                return _tokens.Count;
            }
        }
    }

    private void CleanupExpired()
    {
        var now = timeProvider.GetUtcNow();
        foreach (var item in _tokens)
        {
            if (item.Value < now) _tokens.TryRemove(item.Key, out _);
        }
    }
}
sealed class HeartbeatSignatureVerifier(DashboardSettings settings, TimeProvider timeProvider)
{
    private readonly ConcurrentDictionary<string, DateTimeOffset> _nonces = new();
    private readonly object _nonceGate = new();

    public bool Verify(string clientId, string timestamp, string nonce, string signatureHex, string body, out string error)
    {
        error = "";
        if (string.IsNullOrWhiteSpace(clientId) || string.IsNullOrWhiteSpace(timestamp) ||
            string.IsNullOrWhiteSpace(nonce) || string.IsNullOrWhiteSpace(signatureHex))
        {
            error = "Missing heartbeat authentication headers.";
            return false;
        }
        if (clientId.Length > 128 || timestamp.Length > 20 || nonce.Length > 128 || signatureHex.Length > 2_048)
        {
            error = "Heartbeat authentication headers exceed the allowed size.";
            return false;
        }
        if (!long.TryParse(timestamp, out var unixSeconds))
        {
            error = "Invalid heartbeat timestamp.";
            return false;
        }
        DateTimeOffset sentAt;
        try
        {
            sentAt = DateTimeOffset.FromUnixTimeSeconds(unixSeconds);
        }
        catch (ArgumentOutOfRangeException)
        {
            error = "Invalid heartbeat timestamp.";
            return false;
        }
        if (Math.Abs((timeProvider.GetUtcNow() - sentAt).TotalSeconds) > settings.HeartbeatSkewSeconds)
        {
            error = "Heartbeat timestamp is outside the allowed window.";
            return false;
        }
        if (!settings.AgentPublicKeys.TryGetValue(clientId, out var publicKeyPath) || !File.Exists(publicKeyPath))
        {
            error = "No configured public key for client.";
            return false;
        }
        if (signatureHex.Length % 2 != 0 || signatureHex.Any(c => !Uri.IsHexDigit(c)))
        {
            error = "Invalid heartbeat signature encoding.";
            return false;
        }

        try
        {
            var canonical = timestamp + "\n" + nonce + "\n" + body;
            using var rsa = RSA.Create();
            rsa.ImportFromPem(File.ReadAllText(publicKeyPath));
            var signature = Convert.FromHexString(signatureHex);
            if (!rsa.VerifyData(Encoding.UTF8.GetBytes(canonical), signature, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1))
            {
                error = "Invalid heartbeat signature.";
                return false;
            }
        }
        catch (Exception ex) when (ex is CryptographicException or FormatException or IOException or UnauthorizedAccessException)
        {
            error = "Heartbeat signature verification failed.";
            return false;
        }

        lock (_nonceGate)
        {
            CleanupNonces();
            if (_nonces.Count >= settings.MaxTrackedNonces)
            {
                error = "Heartbeat nonce capacity is temporarily exhausted.";
                return false;
            }
            var nonceKey = clientId + ":" + nonce;
            if (!_nonces.TryAdd(nonceKey, sentAt.AddSeconds(settings.HeartbeatSkewSeconds)))
            {
                error = "Heartbeat nonce was already used.";
                return false;
            }
        }
        return true;
    }

    private void CleanupNonces()
    {
        var now = timeProvider.GetUtcNow();
        foreach (var item in _nonces)
        {
            if (item.Value < now) _nonces.TryRemove(item.Key, out _);
        }
    }
}
