# Runs only the standalone unit tests. No smoke fixture, --inspect,
# display switching, session locking, driver toggling, or service operations.
# The window test creates its own desktop and never makes it the input desktop.
param(
    [string]$BuildDirectory = (Join-Path $env:TEMP ('BaoCodePrivacyTests-' + [guid]::NewGuid().ToString('N'))),
    [string]$VcEnvironment = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat')
)
$ErrorActionPreference = 'Stop'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$build = [IO.Path]::GetFullPath($BuildDirectory)
if (!(Test-Path -LiteralPath $VcEnvironment -PathType Leaf)) {
    throw "Visual C++ x64 environment was not found: $VcEnvironment. Supply -VcEnvironment with vcvars64.bat."
}
$VcEnvironment = [IO.Path]::GetFullPath($VcEnvironment)
New-Item -ItemType Directory -Path $build -Force | Out-Null
$utf8 = New-Object Text.UTF8Encoding($false)
$tests = @(
    @{ Name = 'capture_display_selection_test'; Extra = @(); Libraries = @() },
    @{ Name = 'privacy_display_test'; Extra = @('privacy_windows.cpp'); Libraries = @('advapi32.lib', 'user32.lib', 'gdi32.lib', 'dwmapi.lib', 'setupapi.lib', 'cfgmgr32.lib', 'wtsapi32.lib') },
    @{ Name = 'privacy_recovery_test'; Extra = @(); Libraries = @('advapi32.lib', 'bcrypt.lib', 'cfgmgr32.lib', 'crypt32.lib', 'newdev.lib', 'ole32.lib', 'rpcrt4.lib', 'setupapi.lib', 'userenv.lib', 'wintrust.lib', 'wtsapi32.lib') },
    @{ Name = 'privacy_client_wait_test'; Extra = @('dxgi_capture.cpp'); Libraries = @('advapi32.lib', 'user32.lib', 'gdi32.lib', 'd3d11.lib', 'dxgi.lib', 'ole32.lib', 'wtsapi32.lib', 'setupapi.lib') },
    @{ Name = 'privacy_windows_test'; Extra = @(); Libraries = @('user32.lib', 'dwmapi.lib') },
    @{ Name = 'vdd_pipe_stop_test'; Extra = @(); Libraries = @('advapi32.lib', 'bcrypt.lib', 'cfgmgr32.lib', 'crypt32.lib', 'newdev.lib', 'ole32.lib', 'rpcrt4.lib', 'setupapi.lib', 'userenv.lib', 'wintrust.lib', 'wtsapi32.lib') }
)

foreach ($test in $tests) {
    $name = $test.Name
    $testBuild = Join-Path $build $name
    New-Item -ItemType Directory -Path $testBuild -Force | Out-Null
    $response = @(
        '/nologo', '/std:c++17', '/W4', '/WX', '/EHsc', '/utf-8', '/MD',
        '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN',
        '/D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR', ('/I"' + $source + '"'), '/Fo.\',
        ('/Fe:' + $name + '.exe'), ('/Fd:' + $name + '.pdb'),
        ('"' + (Join-Path $PSScriptRoot ($name + '.cpp')) + '"')
    )
    foreach ($extra in $test.Extra) { $response += '"' + (Join-Path $source $extra) + '"' }
    $response += '/link'
    $response += $test.Libraries
    [IO.File]::WriteAllLines((Join-Path $testBuild 'compile.rsp'), $response, $utf8)
    $command = @(
        '@echo off', 'chcp 65001 > nul', ('cd /d "' + $testBuild + '"'),
        ('call "' + $VcEnvironment + '" > toolchain.log 2>&1'),
        'if errorlevel 1 exit /b %errorlevel%',
        'where cl > nul 2>&1', 'if errorlevel 1 exit /b %errorlevel%',
        'cl @compile.rsp > compile.log 2>&1', 'exit /b %errorlevel%'
    )
    $commandPath = Join-Path $testBuild 'build.cmd'
    [IO.File]::WriteAllLines($commandPath, $command, $utf8)
    Write-Host "BUILD $name"
    & $env:ComSpec /d /c ('"' + $commandPath + '"')
    $buildExit = $LASTEXITCODE
    if ($buildExit -ne 0) {
        foreach ($log in @('toolchain.log', 'compile.log')) {
            $logPath = Join-Path $testBuild $log
            if (Test-Path -LiteralPath $logPath -PathType Leaf) {
                Write-Host "--- $logPath"
                Get-Content -LiteralPath $logPath -Tail 70
            }
        }
        throw "Compilation failed for $name (exit $buildExit). Logs and response file: $testBuild"
    }
    $executable = Join-Path $testBuild ($name + '.exe')
    Write-Host "RUN   $name"
    # Intentionally no arguments: privacy_display_test stays on its pure path.
    $output = & $executable 2>&1
    $testExit = $LASTEXITCODE
    $lines = @($output | ForEach-Object { $_.ToString() })
    [IO.File]::WriteAllLines((Join-Path $testBuild 'test.log'), [string[]]$lines, $utf8)
    foreach ($line in $lines) { Write-Host $line }
    if ($testExit -ne 0) {
        throw "Test failed for $name (exit $testExit). Log: $(Join-Path $testBuild 'test.log')"
    }
    Write-Host "PASS  $name"
}
Write-Host "PASS: all $($tests.Count) privacy unit tests. Build and test logs: $build"
