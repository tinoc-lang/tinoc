$ErrorActionPreference = "Stop"

$Compiler = if ($env:CC) { $env:CC } else { "clang" }
$Bin = ".\build.exe"
$Src = ".\build.c"

if (-not (Get-Command $Compiler -ErrorAction SilentlyContinue)) {
    if (Get-Command "gcc" -ErrorAction SilentlyContinue) {
        $Compiler = "gcc"
    } else {
        Write-Error "[build.ps1] error: no C23 compiler found (tried clang and gcc)"
        exit 1
    }
}

$RemainingArgs = @($args)
$ForceBootstrap = $false

if ($RemainingArgs.Count -gt 0 -and $RemainingArgs[0] -eq "bootstrap") {
    $ForceBootstrap = $true
    if ($RemainingArgs.Count -gt 1) {
        $RemainingArgs = $RemainingArgs[1..($RemainingArgs.Count - 1)]
    } else {
        $RemainingArgs = @()
    }
}

$NeedsBuild = $ForceBootstrap -or (-not (Test-Path $Bin))
if (-not $NeedsBuild) {
    $SrcTime = (Get-Item $Src).LastWriteTimeUtc
    $BinTime = (Get-Item $Bin).LastWriteTimeUtc
    if ($SrcTime -gt $BinTime) {
        $NeedsBuild = $true
    }
}

if ($NeedsBuild) {
    Write-Host "[build.ps1] compiling $Src -> $Bin"
    & $Compiler -std=c23 -O1 -Wall -Wextra $Src -o $Bin
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

if ($ForceBootstrap -and $RemainingArgs.Count -eq 0) {
    exit 0
}

if ($RemainingArgs.Count -gt 0 -and $RemainingArgs[0] -eq "distclean") {
    & $Bin clean
    if (Test-Path $Bin) { Remove-Item -Force $Bin }
    if (Test-Path ".\build.tmp") { Remove-Item -Force ".\build.tmp" }
    Write-Host "[build.ps1] removed $Bin"
    exit 0
}

& $Bin @RemainingArgs
exit $LASTEXITCODE

