[CmdletBinding()]
param(
    [string]$Prefix = (Join-Path $env:LOCALAPPDATA "tinoc"),
    [switch]$NoBuild,
    [switch]$Uninstall,
    [switch]$Help
)

$ErrorActionPreference = "Stop"

# === theme (synced with src/cli.c + src/term.h) ===

$UseColor = [string]::IsNullOrEmpty($env:NO_COLOR)
$E = [char]27
$C_BOLD   = if ($UseColor) { "$E[1m" }  else { "" }
$C_DIM    = if ($UseColor) { "$E[2m" }  else { "" }
$C_RED    = if ($UseColor) { "$E[31m" } else { "" }
$C_GREEN  = if ($UseColor) { "$E[32m" } else { "" }
$C_YELLOW = if ($UseColor) { "$E[33m" } else { "" }
$C_CYAN   = if ($UseColor) { "$E[36m" } else { "" }
$C_RESET  = if ($UseColor) { "$E[0m" }  else { "" }

function Show-Help {
    Write-Host "${C_BOLD}${C_CYAN}tinoc${C_RESET} ${C_DIM}installer (Windows)${C_RESET}"
    Write-Host "  ${C_DIM}╭─[${C_RESET} ${C_BOLD}usage${C_RESET} ${C_DIM}]${C_RESET}"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_BOLD}.\install.ps1${C_RESET}                  build and install tinoc + std"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Prefix <dir>${C_RESET}   install into custom directory"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -NoBuild${C_RESET}        skip build, install existing .\out\tinoc.exe"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Uninstall${C_RESET}      remove installed tinoc, std, and env vars"
    Write-Host "  ${C_DIM}╰─${C_RESET} ${C_YELLOW}.\install.ps1 -Help${C_RESET}           show this help"
    Write-Host ""
    Write-Host "  ${C_DIM}default prefix:${C_RESET} $(Join-Path $env:LOCALAPPDATA 'tinoc')"
}

function Fail-Install([string]$Message) {
    Write-Host "${C_BOLD}${C_RED}tinoc[INSTALL]${C_RESET} ${C_BOLD}error:${C_RESET} $Message"
    exit 1
}

if ($Help) {
    Show-Help
    exit 0
}

$BinDir  = Join-Path $Prefix "bin"
$StdDir  = Join-Path $Prefix "std"
$BinDest = Join-Path $BinDir "tinoc.exe"

Push-Location $PSScriptRoot
try {
    # === uninstall ===
    if ($Uninstall) {
        if (Test-Path $BinDest) {
            Remove-Item -Force $BinDest
        }
        if (Test-Path $StdDir) {
            Remove-Item -Recurse -Force $StdDir
        }

        # Clean User PATH entry
        $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
        if (-not [string]::IsNullOrEmpty($UserPath)) {
            $Parts = $UserPath -split ';' | Where-Object { $_ -and ($_ -ne $BinDir) }
            [Environment]::SetEnvironmentVariable("Path", ($Parts -join ';'), "User")
        }

        # Clear User TINOC_STD if it points to this install
        $CurStd = [Environment]::GetEnvironmentVariable("TINOC_STD", "User")
        if ($CurStd -eq $StdDir) {
            [Environment]::SetEnvironmentVariable("TINOC_STD", $null, "User")
        }

        Write-Host "${C_BOLD}${C_CYAN}tinoc[UNINSTALL]${C_RESET}${C_BOLD}: $Prefix${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} bin   ${C_DIM}$BinDest${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} std   ${C_DIM}$StdDir${C_RESET}"
        Write-Host "  ${C_DIM}╰─${C_RESET} ${C_BOLD}${C_GREEN}ok${C_RESET}    removed"
        exit 0
    }

    # === build ===
    if (-not $NoBuild) {
        if (-not (Test-Path ".\build.ps1")) {
            Fail-Install "build.ps1 not found in '$PSScriptRoot'"
        }
        & .\build.ps1
        if ($LASTEXITCODE -ne 0) {
            Fail-Install "build.ps1 failed with exit code $LASTEXITCODE"
        }
    }

    $BuiltBin = ".\out\tinoc.exe"
    if (-not (Test-Path $BuiltBin)) {
        Fail-Install "compiled binary '$BuiltBin' not found (run without -NoBuild)"
    }

    # === install binary & std ===
    New-Item -ItemType Directory -Force -Path $BinDir | Out-Null
    Copy-Item -Force $BuiltBin $BinDest

    if (Test-Path ".\std") {
        if (Test-Path $StdDir) {
            Remove-Item -Recurse -Force $StdDir
        }
        New-Item -ItemType Directory -Force -Path $StdDir | Out-Null
        Copy-Item -Recurse -Force ".\std\*" $StdDir
    }

    # === configure User PATH and TINOC_STD ===
    $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    $PathParts = if ([string]::IsNullOrEmpty($UserPath)) { @() } else { $UserPath -split ';' | Where-Object { $_ } }
    if ($PathParts -notcontains $BinDir) {
        $NewPath = ($PathParts + $BinDir) -join ';'
        [Environment]::SetEnvironmentVariable("Path", $NewPath, "User")
        $env:Path = "$BinDir;$env:Path"
    }

    if (Test-Path $StdDir) {
        [Environment]::SetEnvironmentVariable("TINOC_STD", $StdDir, "User")
        $env:TINOC_STD = $StdDir
    }

    # === report ===
    Write-Host "${C_BOLD}${C_CYAN}tinoc[INSTALL]${C_RESET}${C_BOLD}: $Prefix${C_RESET}"
    Write-Host "  ${C_DIM}╭─[${C_RESET} ${C_CYAN}installed${C_RESET} ${C_DIM}]${C_RESET}"
    Write-Host "  ${C_DIM}├─${C_RESET} bin   ${C_DIM}$BinDest${C_RESET}"
    if (Test-Path $StdDir) {
        Write-Host "  ${C_DIM}├─${C_RESET} std   ${C_DIM}$StdDir${C_RESET}"
    }
    Write-Host "  ${C_DIM}├─${C_RESET} env   ${C_DIM}PATH & TINOC_STD updated (User)${C_RESET}"
    Write-Host "  ${C_DIM}╰─${C_RESET} ${C_BOLD}${C_GREEN}ok${C_RESET}    ready (restart terminal if 'tinoc' is not found)"
}
finally {
    Pop-Location
}
