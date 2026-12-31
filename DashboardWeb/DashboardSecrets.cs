interface ISecretProvider
{
    string? GetSecret(string environmentVariableName);
}

sealed class EnvironmentSecretProvider : ISecretProvider
{
    public string? GetSecret(string environmentVariableName) =>
        Environment.GetEnvironmentVariable(environmentVariableName);
}
