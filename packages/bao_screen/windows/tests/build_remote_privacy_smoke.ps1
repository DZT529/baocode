param(
    [string]$BuildDirectory = (Join-Path $env:TEMP ('BaoCodePrivacyFixtureBuild-' + [guid]::NewGuid().ToString('N'))),
    [string]$VcEnvironment = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat')
)
$ErrorActionPreference = 'Stop'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$build = [IO.Path]::GetFullPath($BuildDirectory)
if (!(Test-Path -LiteralPath $VcEnvironment -PathType Leaf)) { throw 'Visual C++ x64 environment was not found' }
New-Item -ItemType Directory -Path $build -Force | Out-Null
$utf8 = New-Object Text.UTF8Encoding($false)
$response = @(
    '/nologo', '/std:c++17', '/W4', '/WX', '/EHsc', '/utf-8', '/MD',
    '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN',
    '/D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR', ('/I"' + $source + '"'), '/Fo.\',
    '/Fe:remote_privacy_smoke.exe', '/Fd:remote_privacy_smoke.pdb',
    ('"' + (Join-Path $PSScriptRoot 'remote_privacy_smoke.cpp') + '"'),
    ('"' + (Join-Path $source 'secure_capture_client.cpp') + '"'),
    ('"' + (Join-Path $source 'dxgi_capture.cpp') + '"'),
    '/link', 'advapi32.lib', 'user32.lib', 'gdi32.lib', 'd3d11.lib', 'dxgi.lib', 'ole32.lib', 'wtsapi32.lib', 'setupapi.lib'
)
[IO.File]::WriteAllLines((Join-Path $build 'compile.rsp'), $response, $utf8)
$command = @(
    '@echo off', 'chcp 65001 > nul', ('cd /d "' + $build + '"'),
    ('call "' + $VcEnvironment + '" > toolchain.log 2>&1'),
    'if errorlevel 1 exit /b %errorlevel%',
    'cl @compile.rsp > compile.log 2>&1', 'exit /b %errorlevel%'
)
$commandPath = Join-Path $build 'build.cmd'
[IO.File]::WriteAllLines($commandPath, $command, $utf8)
& $env:ComSpec /d /c ('"' + $commandPath + '"')
$buildExit = $LASTEXITCODE
if ($buildExit -ne 0) {
    Get-Content -LiteralPath (Join-Path $build 'compile.log') -Tail 70 -ErrorAction SilentlyContinue
    throw "Smoke compilation failed ($buildExit): $build"
}
$executable = Join-Path $build 'remote_privacy_smoke.exe'
[ordered]@{ success=$true; executable=$executable; sha256=(Get-FileHash -LiteralPath $executable -Algorithm SHA256).Hash; compileLog=(Join-Path $build 'compile.log') } | ConvertTo-Json -Compress
