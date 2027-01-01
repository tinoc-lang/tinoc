[CmdletBinding()]
param(
    [string]$Prefix = $(if ($env:TINOC_PREFIX) { $env:TINOC_PREFIX } else { Join-Path $env:USERPROFILE ".tinoc" }),
    [string]$Version = $(if ($env:TINOC_VERSION) { $env:TINOC_VERSION } else { "" }),
    [switch]$Rolling,
    [switch]$NoBuild,
    [switch]$NoPath,
    [switch]$Helix,
    [switch]$Force,
    [switch]$Check,
    [switch]$Uninstall,
    [switch]$Help
)

if ($env:TINOC_ROLLING -in @("1", "true", "TRUE")) { $Rolling = $true }
if ($env:TINOC_HELIX   -in @("1", "true", "TRUE")) { $Helix   = $true }
if ($env:TINOC_FORCE   -in @("1", "true", "TRUE")) { $Force   = $true }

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
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Helix${C_RESET}          configure Helix for tinoc lsp, fmt & .tncc"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Version <tag>${C_RESET}  download & install a specific GitHub release"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Rolling${C_RESET}        download & install the latest rolling build"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Force${C_RESET}          reinstall even if version is already current"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Check${C_RESET}          check installed version against GitHub releases"
    Write-Host "  ${C_DIM}├─${C_RESET} ${C_YELLOW}.\install.ps1 -Uninstall${C_RESET}      remove installed tinoc, std, syntax, and env vars"
    Write-Host "  ${C_DIM}╰─${C_RESET} ${C_YELLOW}.\install.ps1 -Help${C_RESET}           show this help"
    Write-Host ""
    Write-Host "  ${C_DIM}default dir:${C_RESET} $DefaultPrefix"
}

function Fail-Install([string]$Message) {
    Write-Host "${C_BOLD}${C_RED}tinoc[INSTALL]${C_RESET} ${C_BOLD}error:${C_RESET} $Message"
    exit 1
}

function Remove-HelixManagedBlock([string]$Path, [string]$Tag) {
    if (-not (Test-Path $Path)) { return }
    $Raw = Get-Content -Path $Path -Raw
    if ([string]::IsNullOrEmpty($Raw)) { return }
    $Pattern = "(?ms)\r?\n?# >>> $([regex]::Escape($Tag)) >>>.*?# <<< $([regex]::Escape($Tag)) <<<\r?\n?"
    $Updated = [regex]::Replace($Raw, $Pattern, "`n")
    Set-Content -Path $Path -Value $Updated.TrimEnd() -Encoding UTF8
}

function Configure-Helix {
    $HxDir   = Join-Path $env:APPDATA "helix"
    $HxCfg   = Join-Path $HxDir "languages.toml"
    $HxQDir  = Join-Path $HxDir "runtime\queries\tncc"
    New-Item -ItemType Directory -Force -Path $HxDir, $HxQDir | Out-Null
    foreach ($qf in @("highlights.scm", "indents.scm", "textobjects.scm")) {
        $qp = Join-Path $HxQDir $qf
        if (-not (Test-Path $qp)) {
            Set-Content -Path $qp -Value "; inherits: json5" -Encoding UTF8
        }
    }

    $TnccBlock = @"

# >>> tinoc-tncc >>>
[[language]]
name = "tncc"
scope = "source.tncc"
file-types = ["tncc"]
grammar = "json5"
comment-token = "//"
block-comment-tokens = { start = "/*", end = "*/" }
indent = { tab-width = 4, unit = "    " }
# <<< tinoc-tncc <<<
"@

    if ((Test-Path $HxCfg) -and (Select-String -Path $HxCfg -Pattern '# >>> tinoc-lsp >>>' -Quiet)) {
        Remove-HelixManagedBlock -Path $HxCfg -Tag "tinoc-lsp"
        Remove-HelixManagedBlock -Path $HxCfg -Tag "tinoc-tncc"
    }

    if ((Test-Path $HxCfg) -and (Select-String -Path $HxCfg -Pattern '\[language-server\.tinoc-lsp\]' -Quiet)) {
        if (-not (Select-String -Path $HxCfg -Pattern 'name\s*=\s*"tncc"' -Quiet)) {
            Add-Content -Path $HxCfg -Value $TnccBlock -Encoding UTF8
            return "added .tncc language ($HxCfg)"
        }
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
        if (-not (Select-String -Path $HxCfg -Pattern 'name\s*=\s*"tncc"' -Quiet)) {
            Add-Content -Path $HxCfg -Value $TnccBlock -Encoding UTF8
        }
        return "added server & .tncc block ($HxCfg)"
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
roots = ["tinoc.tncc", ".tinoc", ".git"]
comment-tokens = ["//", "///"]
block-comment-tokens = { start = "/*", end = "*/" }
indent = { tab-width = 4, unit = "    " }
formatter = { command = "tinoc", args = ["fmt", "--stdin"] }
auto-format = true
language-servers = ["tinoc-lsp"]

[[language]]
name = "tncc"
scope = "source.tncc"
file-types = ["tncc"]
grammar = "json5"
comment-token = "//"
block-comment-tokens = { start = "/*", end = "*/" }
indent = { tab-width = 4, unit = "    " }
# <<< tinoc-lsp <<<
"@
    Add-Content -Path $HxCfg -Value $Block -Encoding UTF8
    return "configured tinoc + .tncc ($HxCfg)"
}

if ($Help) {
    Show-Help
    exit 0
}

$BinDir    = Join-Path $Prefix "bin"
$StdDir    = Join-Path $Prefix "std"
$SyntaxDir = Join-Path $Prefix "syntax"
$FontsDir  = Join-Path $Prefix "fonts"
$BinDest     = Join-Path $BinDir "tinoc.exe"
$BinOld      = Join-Path $BinDir "tinoc.exe.old"
$VersionFile = Join-Path $Prefix "VERSION"

$WorkDir = if ([string]::IsNullOrEmpty($PSScriptRoot)) { (Get-Location).Path } else { $PSScriptRoot }
$RemoteTmp = ""
Push-Location $WorkDir
try {
    # === uninstall ===
    if ($Uninstall) {
        if (Test-Path $BinDest)     { Remove-Item -Force $BinDest }
        if (Test-Path $BinOld)      { Remove-Item -Force $BinOld }
        if (Test-Path $BinDir) {
            Get-ChildItem -Path $BinDir -Filter "*.dll" -ErrorAction SilentlyContinue | ForEach-Object {
                Remove-Item -Force $_.FullName -ErrorAction SilentlyContinue
            }
        }
        if (Test-Path $StdDir)      { Remove-Item -Recurse -Force $StdDir }
        if (Test-Path $SyntaxDir)   { Remove-Item -Recurse -Force $SyntaxDir }
        if (Test-Path $FontsDir)    { Remove-Item -Recurse -Force $FontsDir }
        if (Test-Path $VersionFile) { Remove-Item -Force $VersionFile }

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
        $CurFonts = [Environment]::GetEnvironmentVariable("TINOC_FONTS", "User")
        if ($CurFonts -eq $FontsDir) {
            [Environment]::SetEnvironmentVariable("TINOC_FONTS", $null, "User")
        }

        Write-Host "${C_BOLD}${C_CYAN}tinoc[UNINSTALL]${C_RESET}${C_BOLD}: $Prefix${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} bin    ${C_DIM}$BinDest${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} std    ${C_DIM}$StdDir${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} syntax ${C_DIM}$SyntaxDir${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} fonts  ${C_DIM}$FontsDir${C_RESET}"
        Write-Host "  ${C_DIM}╰─${C_RESET} ${C_BOLD}${C_GREEN}ok${C_RESET}     removed"
        exit 0
    }

    $Repo = if ($env:TINOC_REPO) { $env:TINOC_REPO } else { "tinoc-lang/tinoc" }

    # === version check mode (-Check) ===
    if ($Check) {
        $CurVer = if (Test-Path $BinDest) { (& $BinDest --version 2>$null | Select-Object -First 1) } else { "not installed" }
        $LatestTag = ""
        try {
            $Rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -TimeoutSec 5
            $LatestTag = $Rel.tag_name
        } catch {}
        $CurStamp = ""
        if (Test-Path $VersionFile) {
            $CurStamp = ((Get-Content -Path $VersionFile -Raw) -replace "`r?`n", " ").Trim()
        }
        Write-Host "${C_BOLD}${C_CYAN}tinoc[CHECK]${C_RESET}"
        Write-Host "  ${C_DIM}├─${C_RESET} installed  ${C_CYAN}$CurVer${C_RESET}"
        if (-not [string]::IsNullOrEmpty($CurStamp)) {
            Write-Host "  ${C_DIM}├─${C_RESET} stamp      ${C_DIM}$CurStamp${C_RESET}"
        }
        if (-not [string]::IsNullOrEmpty($LatestTag)) {
            Write-Host "  ${C_DIM}╰─${C_RESET} latest     ${C_GREEN}$LatestTag${C_RESET} (https://github.com/$Repo/releases)"
        } else {
            Write-Host "  ${C_DIM}╰─${C_RESET} latest     ${C_YELLOW}rolling (no stable release or GitHub API unreachable)${C_RESET}"
        }
        exit 0
    }

    # === remote download mode (irm ... | iex, -Rolling, or -Version) ===
    $NeedRemote = (-not [string]::IsNullOrEmpty($Version)) -or $Rolling -or ((-not (Test-Path ".\build.ps1")) -and (-not (Test-Path ".\out\tinoc.exe")))
    if ($NeedRemote) {
        $Tag = $Version
        if ([string]::IsNullOrEmpty($Tag)) {
            if ($Rolling) {
                $Tag = "rolling"
            } else {
                try {
                    $Rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -TimeoutSec 10
                    $Tag = $Rel.tag_name
                } catch {}
                if ([string]::IsNullOrEmpty($Tag)) {
                    $Tag = "rolling"
                }
            }
        }

        $Pkg = "tinoc-$Tag-windows-x86_64"
        $ZipName = "$Pkg.zip"
        $BaseUrl = "https://github.com/$Repo/releases/download/$Tag"
        $RemoteTmp = Join-Path $env:TEMP ("tinoc_install_" + [Guid]::NewGuid().ToString("N"))
        New-Item -ItemType Directory -Force -Path $RemoteTmp | Out-Null

        Write-Host "${C_BOLD}${C_CYAN}tinoc[FETCH]${C_RESET} ${C_BOLD}$Tag${C_RESET} (windows-x86_64)"
        $ZipPath = Join-Path $RemoteTmp $ZipName
        try {
            Invoke-WebRequest -Uri "$BaseUrl/$ZipName" -OutFile $ZipPath -UseBasicParsing
        } catch {
            Fail-Install "failed to download $BaseUrl/$ZipName"
        }

        # Verify SHA-256 checksum when SHA256SUMS.txt is available
        $SumsPath = Join-Path $RemoteTmp "SHA256SUMS.txt"
        $HasSums = $false
        try {
            Invoke-WebRequest -Uri "$BaseUrl/SHA256SUMS.txt" -OutFile $SumsPath -UseBasicParsing
            $HasSums = $true
        } catch {
            Write-Host "${C_BOLD}${C_YELLOW}tinoc[FETCH]${C_RESET} ${C_BOLD}warning:${C_RESET} SHA256SUMS.txt unavailable; skipping checksum verification"
        }
        if ($HasSums) {
            $MatchLine = Get-Content -Path $SumsPath | Where-Object { $_ -match "\s\*?$([regex]::Escape($ZipName))$" } | Select-Object -First 1
            if (-not [string]::IsNullOrEmpty($MatchLine)) {
                $ExpectedSha = ($MatchLine -split "\s+")[0].ToLowerInvariant()
                $ActualSha = (Get-FileHash -Path $ZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
                if ($ActualSha -ne $ExpectedSha) {
                    Fail-Install "SHA-256 checksum mismatch for $ZipName (expected $ExpectedSha, got $ActualSha)"
                }
            }
        }

        Expand-Archive -Path $ZipPath -DestinationPath $RemoteTmp -Force
        $ExtractedDir = Join-Path $RemoteTmp $Pkg
        if (-not (Test-Path $ExtractedDir)) {
            Fail-Install "unexpected archive layout (missing '$Pkg')"
        }
        Set-Location $ExtractedDir
        $NoBuild = $true
    }

    # === auto-detect pre-built release archive ===
    if ((-not $NoBuild) -and (-not (Test-Path ".\build.ps1")) -and (Test-Path ".\out\tinoc.exe")) {
        $NoBuild = $true
    }

    # === skip reinstall when archive VERSION matches installed VERSION ===
    if ((-not $Force) -and (Test-Path ".\VERSION") -and (Test-Path $VersionFile) -and (Test-Path $BinDest)) {
        $SrcStamp = (Get-Content -Path ".\VERSION" -Raw).Trim()
        $DstStamp = (Get-Content -Path $VersionFile -Raw).Trim()
        if ($SrcStamp -eq $DstStamp) {
            $CurVer = (& $BinDest --version 2>$null | Select-Object -First 1)
            Write-Host "${C_BOLD}${C_CYAN}tinoc[INSTALL]${C_RESET}${C_BOLD}: $Prefix${C_RESET}"
            Write-Host "  ${C_DIM}╰─${C_RESET} ${C_BOLD}${C_GREEN}ok${C_RESET}     already up to date ($CurVer — pass -Force to reinstall)"
            exit 0
        }
    }

    # === build ===
    if (-not $NoBuild) {
        if (-not (Test-Path ".\build.ps1")) {
            Fail-Install "build.ps1 not found in '$PSScriptRoot' (and no pre-built .\out\tinoc.exe found)"
        }
        & .\build.ps1 release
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
    Get-ChildItem -Path ".\out" -Filter "*.dll" -ErrorAction SilentlyContinue | ForEach-Object {
        Copy-Item -Force $_.FullName (Join-Path $BinDir $_.Name)
    }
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

    if (Test-Path ".\fonts") {
        if (Test-Path $FontsDir) {
            Remove-Item -Recurse -Force $FontsDir
        }
        New-Item -ItemType Directory -Force -Path $FontsDir | Out-Null
        Copy-Item -Recurse -Force ".\fonts\*" $FontsDir
    }

    # === verify installed binary ===
    $InstalledVer = (& $BinDest --version 2>$null | Select-Object -First 1)
    if ([string]::IsNullOrEmpty($InstalledVer)) {
        $InstalledVer = "tinoc"
    }
    if (Test-Path ".\VERSION") {
        Copy-Item -Force ".\VERSION" $VersionFile
    } else {
        Set-Content -Path $VersionFile -Value "version=$InstalledVer" -Encoding UTF8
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

        $NormPrefix = $Prefix.TrimEnd('\', '/').ToLowerInvariant()
        $NormDefault = $DefaultPrefix.TrimEnd('\', '/').ToLowerInvariant()
        if (($NormPrefix -ne $NormDefault) -and (Test-Path $StdDir)) {
            [Environment]::SetEnvironmentVariable("TINOC_STD", $StdDir, "User")
            $env:TINOC_STD = $StdDir
        }
        if (($NormPrefix -ne $NormDefault) -and (Test-Path $FontsDir)) {
            [Environment]::SetEnvironmentVariable("TINOC_FONTS", $FontsDir, "User")
            $env:TINOC_FONTS = $FontsDir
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
    if (Test-Path $FontsDir) {
        Write-Host "  ${C_DIM}├─${C_RESET} fonts  ${C_DIM}$FontsDir${C_RESET}"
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
    if ((-not [string]::IsNullOrEmpty($RemoteTmp)) -and (Test-Path $RemoteTmp)) {
        Remove-Item -Recurse -Force $RemoteTmp -ErrorAction SilentlyContinue
    }
}
