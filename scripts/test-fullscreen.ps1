param(
    [string]$Module = 'build\out\vesktop_media.node',
    [string]$Electron = $env:ELECTRON,
    [string]$Application
)
$ErrorActionPreference = 'Stop'
if (![Environment]::Is64BitOperatingSystem -or [Environment]::OSVersion.Version.Build -lt 19041) {
    throw 'E_OS: Windows 10 2004 or later, x64 required.'
}
foreach ($file in 'fake-sfu.js','fullscreen-marker.js') {
    if (!(Test-Path -LiteralPath "$PSScriptRoot\..\tools\$file")) { throw "E_FILE_MISSING: $file. Extract the entire ZIP." }
}
if ((Get-Process -Id $PID).SessionId -eq 0) { throw 'Run this test in an interactive Windows desktop session.' }
if (!$Electron) {
    $Electron = "$PSScriptRoot\..\..\..\node_modules\electron\dist\electron.exe"
    if (!(Test-Path $Electron)) { $Electron = (Get-Command node.exe).Source }
}
Write-Host "Runtime: $Electron"
$Electron = (Resolve-Path -LiteralPath $Electron).Path
if (!$PSBoundParameters.ContainsKey('Module')) {
    $Module = "$PSScriptRoot\..\$Module"
    if (!(Test-Path $Module)) { $Module = "$PSScriptRoot\..\..\..\dist\vesktop_media\vesktop_media.node" }
}
$Module = (Resolve-Path -LiteralPath $Module).Path
$work = Join-Path $env:TEMP ("vesktop-fullscreen-" + [guid]::NewGuid())
New-Item -ItemType Directory $work | Out-Null
Write-Host "Logs: $work"
if (!$Application) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (!$vs) { throw 'Install Visual Studio C++ Build Tools.' }
    $Application = "$work\fullscreen.exe"
    $source = "$PSScriptRoot\..\tools\fullscreen.cpp"
    $vcvars = "$vs\VC\Auxiliary\Build\vcvars64.bat"
    cmd.exe /d /c "call `"$vcvars`" >nul && cl /nologo /EHsc /std:c++17 /O2 /Fo`"$work\fullscreen.obj`" /Fe`"$Application`" `"$source`" d3d11.lib user32.lib"
    if ($LASTEXITCODE) { throw 'D3D11 test application build failed' }
}
$Application = (Resolve-Path -LiteralPath $Application).Path
$failed = 0
$oldNode = $env:ELECTRON_RUN_AS_NODE
$env:ELECTRON_RUN_AS_NODE = '1'
try {
    $modes = @(& $Application list)
    if ($LASTEXITCODE -ne 0 -or !$modes.Count) { throw "E_DISPLAY_QUERY: $modes" }
    $original = $modes[0]
    Write-Host "Desktop: $original"
    $alternatives = @($modes | Select-Object -Skip 1)
    if (!$alternatives.Count) {
        Write-Host 'E_NO_LOWER_MODE: testing legacy D3D9 requests directly'
        $alternatives = @('try-1024x768','try-800x600') | Where-Object { !$original.StartsWith($_.Substring(4) + '@') }
    }
    foreach ($mode in (@('borderless','exclusive') + $alternatives)) {
        foreach ($target in 'screen','window') {
            $dir = New-Item -ItemType Directory "$work\$mode-$target"
            $app = $null
            $test = $null
            $passed = $false
            try {
                $app = Start-Process $Application -ArgumentList $mode -WorkingDirectory $dir.FullName -PassThru -NoNewWindow -RedirectStandardOutput "$dir\app.log"
                $null = $app.Handle
                for ($i = 0; $i -lt 100 -and !$app.HasExited; $i++) {
                    Start-Sleep -Milliseconds 100
                    if ((Test-Path "$dir\ready") -and (Get-Content "$dir\ready")) { break }
                }
                if ($app.HasExited -or $i -eq 100) { throw "E_D3D_START: no ready signal, exit=$($app.ExitCode)" }
                $id = if ($target -eq 'screen') { 'screen:0' } else { 'window:' + (Get-Content "$dir\ready") }
                $arguments = @("`"$PSScriptRoot\..\tools\fake-sfu.js`"", "`"$Module`"", '--video','VP8','--seconds','6','--screen',$id,'--fullscreen-marker')
                $test = Start-Process $Electron -ArgumentList $arguments -WorkingDirectory $dir.FullName -NoNewWindow -PassThru -RedirectStandardOutput "$dir\sink.log" -RedirectStandardError "$dir\err.log"
                $null = $test.Handle
                if (!$test.WaitForExit(18000)) { throw 'E_TIMEOUT: no result in 18 seconds' }
                if ($app.HasExited) { throw "E_SOURCE_EXIT: D3D11 exited with $($app.ExitCode)" }
                if ($test.ExitCode -ne 0) { throw "E_CAPTURE: runtime exit=$($test.ExitCode), see sink.log and err.log" }
                New-Item -ItemType File "$dir\stop" | Out-Null
                if (!$app.WaitForExit(3000) -or $app.ExitCode -ne 0) { throw "E_SOURCE_STOP: exit=$($app.ExitCode)" }
                $passed = $true
            } catch {
                $failed++
                $reason = "FAIL $mode $target - $_"
                Write-Host $reason
                Set-Content -LiteralPath "$dir\failure.txt" -Value $reason
                Get-Content "$dir\err.log" -Tail 16 -ErrorAction SilentlyContinue
                Get-Content "$dir\sink.log" -Tail 8 -ErrorAction SilentlyContinue
            } finally {
                if ($test -and !$test.HasExited) { $test.Kill() }
                if (!(Test-Path "$dir\stop")) { New-Item -ItemType File "$dir\stop" | Out-Null }
                if ($app -and !$app.WaitForExit(3000)) { $app.Kill() }
                if ($app -and !$app.HasExited) { $app.WaitForExit() }
                $after = @(& $Application list)
                if ($after[0] -ne $original) {
                    $passed = $false
                    $failed++
                    Write-Host "FAIL E_RESTORE: desktop after exit=$($after[0]), recovering $original"
                }
                & $Application "restore-$original"
                if ($LASTEXITCODE -ne 0) { throw "E_RESTORE: failed to restore $original, exit=$LASTEXITCODE" }
                if ($passed) { Write-Host "PASS $mode $target restored=$original" }
                Get-Content "$dir\app.log" -ErrorAction SilentlyContinue
                if (Test-Path -LiteralPath "$dir\sink.log") {
                    Select-String -LiteralPath "$dir\sink.log" -Pattern 'fullscreen marker:|video sink:' -ErrorAction SilentlyContinue | ForEach-Object { Write-Host $_.Line }
                }
            }
        }
    }
} finally {
    $env:ELECTRON_RUN_AS_NODE = $oldNode
}
if ($failed) { throw "$failed fullscreen checks failed. Logs in $work" }
