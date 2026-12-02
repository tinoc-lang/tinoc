[CmdletBinding()]
param(
    [string]$Prefix = (Join-Path $env:USERPROFILE ".tinoc"),
    [switch]$NoBuild,
    [switch]$NoPath,
    [switch]$Helix,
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

$DefaultPrefix = Join-Path $env:USERPROFILE ".tinoc"

function Show-Help {
    Write-Host "${C_BOLD}${C_CYAN}tinoc${C_RESET} ${C_DIM}installer (Windows)${C_RESET}"
    Write-Host "  ${C_DIM}╭─[${C_RESET} ${C_BOLD}usage${C_RESET} ${C_DIM}]${C_RESET}"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_BOLD}.\install.ps1${C_RESET}                  build and install into ~\.tinoc"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Prefix <dir>${C_RESET}   install into custom directory"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -NoBuild${C_RESET}        skip build, install existing .\out\tinoc.exe"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -NoPath${C_RESET}         do not modify User PATH / TINOC_STD"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Helix${C_RESET}          configure Helix editor for tinoc lsp"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Uninstall${C_RESET}      remove installed tinoc, std, syntax, and env vars"
    Write-Host "  ${C_DIM}╰─${C_RESET} ${C_YELLOW}.\install.ps1 -Help${C_RESET}           show this help"
    Write-Host ""
    Write-Host "  ${C_DIM}default dir:${C_RESET} $DefaultPrefix"
}

function Fail-Install([string]$Message) {
    Write-Host "${C_BOLD}${C_RED}tinoc[INSTALL]${C_RESET} ${C_BOLD}error:${C_RESET} $Message"
    exit 1
}

function Configure-Helix {
    $HxDir = Join-Path $env:APPDATA "helix"
    $HxCfg = Join-Path $HxDir "languages.toml"
    New-Item -ItemType Directory -Force -Path $HxDir | Out-Null

    if ((Test-Path $HxCfg) -and (Select-String -Path $HxCfg -Pattern '\[language-server\.tinoc-lsp\]' -Quiet)) {
        return "already configured ($HxCfg)"
    }

    if ((Test-Path $HxCfg) -and (Select-String -Path $HxCfg -Pattern 'name\s*=\s*"tinoc"' -Quiet)) {
        $ServerOnly = @"

# >>> tinoc-lsp >>>
[language-server.tinoc-lsp]
command = "tinoc"
args = ["lsp"]
# <<< tinoc-lsp <<<
"@
        Add-Content -Path $HxCfg -Value $ServerOnly -Encoding UTF8
        return "added server block ($HxCfg - add language-servers = [""tinoc-lsp""] to existing [[language]])"
    }

    $Block = @"

# >>> tinoc-lsp >>>
[language-server.tinoc-lsp]
command = "tinoc"
args = ["lsp"]

[[language]]
name = "tinoc"
scope = "source.tinoc"
file-types = ["tnc"]
comment-token = "//"
block-comment-tokens = { start = "/*", end = "*/" }
indent = { tab-width = 4, unit = "    " }
auto-format = true
language-servers = ["tinoc-lsp"]
# <<< tinoc-lsp <<<
"@
    Add-Content -Path $HxCfg -Value $Block -Encoding UTF8
    return "configured ($HxCfg)"
}

if ($Help) {
    Show-Help
    exit 0
}

$BinDir    = Join-Path $Prefix "bin"
$StdDir    = Join-Path $Prefix "std"
$SyntaxDir = Join-Path $Prefix "syntax"
$BinDest   = Join-Path $BinDir "tinoc.exe"
$BinOld    = Join-Path $BinDir "tinoc.exe.old"

Push-Location $PSScriptRoot
try {
    # === uninstall ===
    if ($Uninstall) {
        if (Test-Path $BinDest)   { Remove-Item -Force $BinDest }
        if (Test-Path $BinOld)    { Remove-Item -Force $BinOld }
        if (Test-Path $StdDir)    { Remove-Item -Recurse -Force $StdDir }
        if (Test-Path $SyntaxDir) { Remove-Item -Recurse -Force $SyntaxDir }

        if ((Test-Path $BinDir) -and ((Get-ChildItem -Force $BinDir | Measure-Object).Count -eq 0)) {
            Remove-Item -Force $BinDir
        }
        if ((Test-Path $Prefix) -and ((Get-ChildItem -Force $Prefix | Measure-Object).Count -eq 0)) {
            Remove-Item -Force $Prefix
        }

        $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
        if (-not [string]::IsNullOrEmpty($UserPath)) {
            $Parts = $UserPath -split ';' | Where-Object { $_ -and ($_ -ne $BinDir) }
            [Environment]::SetEnvironmentVariable("Path", ($Parts -join ';'), "User")
        }

        $CurStd = [Environment]::GetEnvironmentVariable("TINOC_STD", "User")
        if ($CurStd -eq $StdDir) {
            [Environment]::SetEnvironmentVariable("TINOC_STD", $null, "User")
        }

        Write-Host "${C_BOLD}${C_CYAN}tinoc[UNINSTALL]${C_RESET}${C_BOLD}: $Prefix${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} bin    ${C_DIM}$BinDest${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} std    ${C_DIM}$StdDir${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} syntax ${C_DIM}$SyntaxDir${C_RESET}"
        Write-Host "  ${C_DIM}╰─${C_RESET} ${C_BOLD}${C_GREEN}ok${C_RESET}     removed"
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

    # === install binary (handle running tinoc lsp lock), std & syntax ===
    New-Item -ItemType Directory -Force -Path $BinDir | Out-Null

    if (Test-Path $BinOld) {
        Remove-Item -Force $BinOld -ErrorAction SilentlyContinue
    }
    if (Test-Path $BinDest) {
        try {
            Move-Item -Force $BinDest $BinOld
        }
        catch {
            Fail-Install "cannot replace '$BinDest' (close editors running 'tinoc lsp' and retry)"
        }
    }
    Copy-Item -Force $BuiltBin $BinDest
    if (Test-Path $BinOld) {
        Remove-Item -Force $BinOld -ErrorAction SilentlyContinue
    }

    if (Test-Path ".\std") {
        if (Test-Path $StdDir) {
            Remove-Item -Recurse -Force $StdDir
        }
        New-Item -ItemType Directory -Force -Path $StdDir | Out-Null
        Copy-Item -Recurse -Force ".\std\*" $StdDir
    }

    if (Test-Path ".\syntax") {
        if (Test-Path $SyntaxDir) {
            Remove-Item -Recurse -Force $SyntaxDir
        }
        New-Item -ItemType Directory -Force -Path $SyntaxDir | Out-Null
        Copy-Item -Recurse -Force ".\syntax\*" $SyntaxDir
    }

    # === verify installed binary ===
    $InstalledVer = (& $BinDest --version 2>$null | Select-Object -First 1)
    if ([string]::IsNullOrEmpty($InstalledVer)) {
        $InstalledVer = "tinoc"
    }

    # === configure User PATH (and TINOC_STD only for non-default prefix) ===
    $EnvStatus = ""
    if (-not $NoPath) {
        $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
        $PathParts = if ([string]::IsNullOrEmpty($UserPath)) { @() } else { $UserPath -split ';' | Where-Object { $_ } }
        if ($PathParts -notcontains $BinDir) {
            $NewPath = ($PathParts + $BinDir) -join ';'
            [Environment]::SetEnvironmentVariable("Path", $NewPath, "User")
            $env:Path = "$BinDir;$env:Path"
        }

        if (($Prefix -ne $DefaultPrefix) -and (Test-Path $StdDir)) {
            [Environment]::SetEnvironmentVariable("TINOC_STD", $StdDir, "User")
            $env:TINOC_STD = $StdDir
        }
        $EnvStatus = "PATH updated (User)"
    }

    $HelixStatus = ""
    if ($Helix) {
        $HelixStatus = Configure-Helix
    }

    # === report ===
    Write-Host "${C_BOLD}${C_CYAN}tinoc[INSTALL]${C_RESET}${C_BOLD}: $Prefix${C_RESET}"
    Write-Host "  ${C_DIM}╭─[${C_RESET} ${C_CYAN}$InstalledVer${C_RESET} ${C_DIM}]${C_RESET}"
    Write-Host "  ${C_DIM}├─${C_RESET} bin    ${C_DIM}$BinDest${C_RESET}"
    if (Test-Path $StdDir) {
        Write-Host "  ${C_DIM}├─${C_RESET} std    ${C_DIM}$StdDir${C_RESET}"
    }
    if (Test-Path $SyntaxDir) {
        Write-Host "  ${C_DIM}├─${C_RESET} syntax ${C_DIM}$SyntaxDir${C_RESET}"
    }
    Write-Host "  ${C_DIM}├─${C_RESET} lsp    ${C_DIM}$BinDest lsp${C_RESET}"
    if (-not [string]::IsNullOrEmpty($EnvStatus)) {
        Write-Host "  ${C_DIM}├─${C_RESET} env    ${C_DIM}$EnvStatus${C_RESET}"
    }
    if (-not [string]::IsNullOrEmpty($HelixStatus)) {
        Write-Host "  ${C_DIM}├─${C_RESET} helix  ${C_DIM}$HelixStatus${C_RESET}"
    }
    Write-Host "  ${C_DIM}╰─${C_RESET} ${C_BOLD}${C_GREEN}ok${C_RESET}     ready (restart terminal if 'tinoc' is not found)"
}
finally {
    Pop-Location
}
