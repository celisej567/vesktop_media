# FFmpeg for Windows (scripts/build-ffmpeg.sh builds our own on Linux): a pinned GPL shared build by BtbN
# (FFmpeg 8.1 with x264, x265 and NVENC), checked against its SHA-256. avcodec, avutil and the DLLs they import go to
# third_party\ffmpeg-win\bin and ship next to the module, which loads them from there only (video/ffmpeg.cc).
# A DLL binds its imports to the DLL it names, so these never mix with Electron's own ffmpeg.dll.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Root = Split-Path -Parent $PSScriptRoot
$Dir = Join-Path $Root 'third_party\ffmpeg-win'

$Release = 'autobuild-2026-11-21-12-37'
$Name = 'ffmpeg-n8.1.3-39-g660b5aa7db-win64-gpl-shared-8.1'
$Sha256 = 'c539b8e0ade5cf0f3ce7368eceb9edf22cb065bbc69b3198e1887f863f67126f'

$shimSource = Join-Path $PSScriptRoot 'vesktop_hw_decode.c'
$shim = Join-Path $Dir 'bin\vesktop_hw_decode.dll'
$stamp = "$Name/" + (Get-FileHash $shimSource -Algorithm SHA256).Hash
if ((Test-Path "$Dir\bin\.stamp") -and (Test-Path $shim)) {
    if ((Get-Content "$Dir\bin\.stamp") -eq $stamp) {
        Write-Host "== FFmpeg already there: $Dir\bin"
        exit 0
    }
}
Write-Host "== FFmpeg $Name"
New-Item -ItemType Directory -Force $Dir | Out-Null
$zip = "$Dir\$Name.zip"
if ($env:VESKTOP_FFMPEG_ARCHIVE) {
    $zip = (Resolve-Path -LiteralPath $env:VESKTOP_FFMPEG_ARCHIVE).Path
    if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $Sha256) {
        throw 'VESKTOP_FFMPEG_ARCHIVE does not match the pinned archive SHA-256'
    }
}
if (-not (Test-Path $zip) -or (Get-FileHash $zip -Algorithm SHA256).Hash -ne $Sha256) {
    & curl.exe -fL -o $zip "https://github.com/BtbN/FFmpeg-Builds/releases/download/$Release/$Name.zip"
    if ($LASTEXITCODE -ne 0) { throw "cannot download $Name (BtbN keeps autobuilds for a while only: pick a newer one)" }
}
if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $Sha256) { throw "$Name.zip: SHA-256 does not match" }
Remove-Item -Recurse -Force "$Dir\x", "$Dir\bin", "$Dir\tools" -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$Dir\x" | Out-Null
& tar.exe -xf $zip -C "$Dir\x"
if ($LASTEXITCODE -ne 0) { throw "cannot unpack $Name.zip" }
New-Item -ItemType Directory -Force "$Dir\bin" | Out-Null
# avcodec imports avutil and swresample; the programs, avformat, avfilter… are not needed
foreach ($pattern in 'avcodec-*.dll', 'avutil-*.dll', 'swresample-*.dll') {
    Copy-Item "$Dir\x\$Name\bin\$pattern" "$Dir\bin\"
}
Copy-Item "$Dir\x\$Name\LICENSE.txt" "$Dir\bin\FFMPEG-LICENSE.txt" -ErrorAction SilentlyContinue
# the whole build, ffmpeg.exe included, for scripts/test.ps1 (it encodes the clips of the video receive cases); not shipped
Move-Item "$Dir\x\$Name\bin" "$Dir\tools"
# Generate MSVC import libraries from the bundled DLL names.
$unpacked = "$Dir\x\$Name"
foreach ($library in @(
    @{ Prefix = 'avcodec'; Symbols = @('avcodec_get_hw_config', 'avcodec_receive_frame') },
    @{ Prefix = 'avutil'; Symbols = @('av_hwdevice_find_type_by_name', 'av_hwdevice_ctx_create', 'av_hwframe_transfer_data', 'av_frame_unref', 'av_buffer_ref') }
)) {
    $dll = Get-ChildItem "$Dir\bin" -Filter "$($library.Prefix)-*.dll" | Select-Object -First 1
    if (-not $dll) { throw "Missing FFmpeg DLL for $($library.Prefix)" }
    $def = "$Dir\x\$($library.Prefix).def"
    @("LIBRARY $($dll.Name)", 'EXPORTS') + $library.Symbols | Set-Content -Encoding ascii $def
    & lib.exe /nologo /machine:x64 "/def:$def" "/out:$Dir\x\$($library.Prefix).lib"
    if ($LASTEXITCODE -ne 0) { throw "Unable to create import library for $($dll.Name)" }
}
& cl.exe /nologo /LD /MD /O2 /std:c11 "/I$unpacked\include" "/Fo$Dir\x\vesktop_hw_decode.obj" $shimSource /link "/OUT:$shim" "/IMPLIB:$Dir\x\vesktop_hw_decode.lib" "$Dir\x\avcodec.lib" "$Dir\x\avutil.lib"
if ($LASTEXITCODE -ne 0) { throw 'Unable to build the FFmpeg hardware decoder shim' }
Remove-Item -Recurse -Force "$Dir\x"
Set-Content "$Dir\bin\.stamp" $stamp
Get-ChildItem "$Dir\bin" -Filter *.dll | ForEach-Object { "$($_.Name) $($_.Length)" }
Write-Host "== done: $Dir\bin"
