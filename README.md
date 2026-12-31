# TransferUDT

Código-fonte do agente e servidor Windows, biblioteca TransferCore, painel web e utilitário de banco de dados.

## Compilação em Windows

Instale o Visual Studio 2022 com MSVC v143, C++ para desktop, SDK do Windows 10/11, .NET SDK 8 e o vcpkg com integração MSBuild. Os três manifestos vcpkg.json especificam as dependências nativas e a revisão de referência. Use um caminho local curto para o clone.

No Developer PowerShell do Visual Studio, na raiz do repositório, execute os comandos abaixo. Para gerar os binários de 32 bits, use Win32 no MSBuild e win-x86 no .NET.

~~~powershell
msbuild ".\AgentUDTC++_v7.2\AgentUDTC++.sln" /m /t:Rebuild /p:Configuration=Release /p:Platform=x64
msbuild ".\ServerUDTC++_v3\ServerUDTC++.sln" /m /t:Rebuild /p:Configuration=Release /p:Platform=x64
dotnet build .\DashboardWeb\DashboardWeb.csproj -c Release -r win-x64
dotnet build .\tools\TransferUDT.DatabaseTool\TransferUDT.DatabaseTool.csproj -c Release -r win-x64
~~~

A compilação usa dependências do vcpkg e NuGet. Configure cada instalação localmente antes de iniciar os serviços. Mantenha certificados, chaves, senhas, bancos e arquivos operacionais fora do controle de versão.
