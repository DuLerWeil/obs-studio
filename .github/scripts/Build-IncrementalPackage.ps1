[CmdletBinding()]
param(
    [ValidateSet('x64', 'arm64')]
    [string] $Architecture = 'x64'
)

$ErrorActionPreference = 'Stop'

if ( $DebugPreference -eq 'Continue' ) {
    $VerbosePreference = 'Continue'
    $InformationPreference = 'Continue'
}

if ( $env:CI -eq $null ) {
    throw "Build-IncrementalPackage.ps1 requires CI environment"
}

if ( $PSVersionTable.PSVersion -lt '7.2.0' ) {
    Write-Warning 'The obs-studio packaging script requires PowerShell Core 7. Install or upgrade your PowerShell version: https://aka.ms/pscore6'
    exit 2
}

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$UtilityFunctions = Get-ChildItem -Path $PSScriptRoot/utils.pwsh/*.ps1 -Recurse
foreach ( $Utility in $UtilityFunctions ) {
    Write-Debug "Loading $($Utility.FullName)"
    . $Utility.FullName
}

function Write-StepSummary {
    param(
        [Parameter(Mandatory)]
        [AllowEmptyString()]
        [AllowEmptyCollection()]
        [string[]] $Lines
    )

    if ( $env:GITHUB_STEP_SUMMARY ) {
        $Lines | Out-File -Append -Encoding utf8 $env:GITHUB_STEP_SUMMARY
    }
}

function Get-EntrySha256 {
    param(
        [Parameter(Mandatory)] [System.IO.Compression.ZipArchiveEntry] $Entry
    )

    $stream = $Entry.Open()
    try {
        $sha = [System.Security.Cryptography.SHA256]::Create()
        try {
            return [System.BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '').ToLowerInvariant()
        } finally {
            $sha.Dispose()
        }
    } finally {
        $stream.Dispose()
    }
}

# The package archives record UTC wall-clock times and ZIP entries carry no
# timezone, so extracted files would show a time eight hours behind the local
# build time. Re-stamp delta entries with the CI timezone instead.
$script:PackageTimeZone = $( try {
    [System.TimeZoneInfo]::FindSystemTimeZoneById('China Standard Time')
} catch {
    [System.TimeZoneInfo]::FindSystemTimeZoneById('Asia/Shanghai')
})

function Get-LocalEntryTime {
    param(
        [Parameter(Mandatory)] [System.IO.Compression.ZipArchiveEntry] $Entry
    )

    $UtcTime = [System.DateTime]::SpecifyKind($Entry.LastWriteTime.DateTime, [System.DateTimeKind]::Utc)
    return [System.DateTimeOffset]::new([System.TimeZoneInfo]::ConvertTimeFromUtc($UtcTime, $script:PackageTimeZone))
}

# Picks the newest full package of the same architecture and branch that is not
# the current commit. Artifacts are listed newest first by the REST API.
function Find-BaselineArtifact {
    param(
        [Parameter(Mandatory)] [string] $Repository,
        [Parameter(Mandatory)] [string] $Branch,
        [Parameter(Mandatory)] [string] $Architecture
    )

    $candidates = New-Object System.Collections.Generic.List[object]

    for ( $page = 1; $page -le 5; $page++ ) {
        $raw = & gh api -H 'Accept: application/vnd.github+json' -H 'X-GitHub-Api-Version: 2022-11-28' `
            "repos/${Repository}/actions/artifacts?per_page=100&page=${page}"
        if ( $LASTEXITCODE -ne 0 ) {
            throw "gh api failed while listing artifacts ($LASTEXITCODE)."
        }

        $data = ($raw -join "`n") | ConvertFrom-Json
        if ( -not $data.artifacts -or $data.artifacts.Count -eq 0 ) {
            break
        }

        foreach ( $artifact in $data.artifacts ) {
            if ( $artifact.name -notlike "obs-studio-windows-${Architecture}-*" ) { continue }
            if ( $artifact.name -like '*-incremental*' ) { continue }
            if ( $artifact.expired ) { continue }
            if ( -not $artifact.workflow_run ) { continue }
            if ( $artifact.workflow_run.head_sha -eq $env:GITHUB_SHA ) { continue }

            $candidates.Add($artifact)
        }

        if ( $data.artifacts.Count -lt 100 ) {
            break
        }
    }

    if ( $candidates.Count -eq 0 ) {
        return $null
    }

    return $candidates |
        Sort-Object -Property @(
            @{ Expression = { if ( $_.workflow_run.head_branch -eq $Branch ) { 1 } else { 0 } }; Descending = $true }
            @{ Expression = { [datetime] $_.created_at }; Descending = $true }
        ) |
        Select-Object -First 1
}

function Build-IncrementalPackage {
    trap {
        Write-Error $_
        exit 2
    }

    $ProjectRoot = Resolve-Path -Path "$PSScriptRoot/../.."
    $BuildRoot = Join-Path $ProjectRoot "build_${Architecture}"

    $Repository = $env:GITHUB_REPOSITORY
    if ( -not $Repository ) { throw 'GITHUB_REPOSITORY is not set.' }
    if ( -not $env:GH_TOKEN ) { throw 'GH_TOKEN is not set.' }

    $Branch = $env:GITHUB_REF_NAME
    $Commit = $env:GITHUB_SHA

    $Package = Get-ChildItem -Path $BuildRoot -Filter "obs-studio-*-windows-${Architecture}.zip" -File |
        Where-Object { $_.Name -notlike '*-incremental.zip' } |
        Select-Object -First 1
    if ( -not $Package ) {
        throw "No package archive found in ${BuildRoot}."
    }

    Log-Group 'Looking up the incremental baseline...'
    $Baseline = Find-BaselineArtifact -Repository $Repository -Branch $Branch -Architecture $Architecture
    if ( -not $Baseline ) {
        Log-Information 'no previous package artifact found, skipping the incremental archive.'
        Write-StepSummary @(
            '### Incremental package 🧩'
            ''
            'No previous full package of the same architecture and branch is available, so no incremental archive was produced.'
        )
        return
    }

    $BaselineBranch = $Baseline.workflow_run.head_branch
    $BaselineSha = $Baseline.workflow_run.head_sha
    Log-Information "baseline: $($Baseline.name) (branch ${BaselineBranch}, commit ${BaselineSha})"

    $TempRoot = Join-Path ([System.IO.Path]::GetTempPath()) "obs-incremental-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory -Force -Path $TempRoot | Out-Null

    try {
        $DownloadDir = Join-Path $TempRoot 'baseline'
        New-Item -ItemType Directory -Force -Path $DownloadDir | Out-Null

        & gh run download $Baseline.workflow_run.id -R $Repository -n $Baseline.name -D $DownloadDir
        if ( $LASTEXITCODE -ne 0 ) {
            throw "Failed to download the baseline artifact ($LASTEXITCODE)."
        }

        $BaselinePackage = Get-ChildItem -Path $DownloadDir -Filter 'obs-studio-*-windows-*.zip' -Recurse -File |
            Select-Object -First 1
        if ( -not $BaselinePackage ) {
            throw 'The baseline artifact did not contain a package archive.'
        }

        $OutDir = Join-Path $BuildRoot 'incremental'
        if ( Test-Path $OutDir ) {
            Remove-Item -Path $OutDir -Recurse -Force
        }
        New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

        $Stem = [System.IO.Path]::GetFileNameWithoutExtension($Package.Name)
        $DeltaPath = Join-Path $OutDir "${Stem}-incremental.zip"
        $DeleteListPath = Join-Path $OutDir 'incremental-delete.txt'
        $InfoPath = Join-Path $OutDir 'incremental-info.txt'

        Log-Group 'Comparing package contents...'
        $BaselineArchive = [System.IO.Compression.ZipFile]::OpenRead($BaselinePackage.FullName)
        $NewArchive = [System.IO.Compression.ZipFile]::OpenRead($Package.FullName)
        $DeltaStream = [System.IO.File]::Open($DeltaPath, [System.IO.FileMode]::Create)
        $DeltaArchive = New-Object System.IO.Compression.ZipArchive($DeltaStream, [System.IO.Compression.ZipArchiveMode]::Create)
        try {
            $BaselineEntries = @{}
            foreach ( $Entry in $BaselineArchive.Entries ) {
                if ( $Entry.FullName.EndsWith('/') ) { continue }
                $BaselineEntries[$Entry.FullName] = $Entry
            }

            $NewNames = New-Object System.Collections.Generic.HashSet[string]
            $Changed = New-Object System.Collections.Generic.List[object]
            foreach ( $Entry in $NewArchive.Entries ) {
                if ( $Entry.FullName.EndsWith('/') ) { continue }
                [void] $NewNames.Add($Entry.FullName)

                $Previous = $BaselineEntries[$Entry.FullName]
                $IsChanged = $true
                if ( $null -ne $Previous ) {
                    if ( $Previous.Length -ne $Entry.Length ) {
                        $IsChanged = $true
                    } else {
                        $IsChanged = (Get-EntrySha256 $Previous) -ne (Get-EntrySha256 $Entry)
                    }
                }

                if ( $IsChanged ) {
                    $Changed.Add($Entry)
                }
            }

            # Copy the changed entries verbatim so the archive can be extracted
            # straight over an existing package directory.
            foreach ( $Entry in $Changed ) {
                $DeltaEntry = $DeltaArchive.CreateEntry($Entry.FullName, [System.IO.Compression.CompressionLevel]::Optimal)
                $DeltaEntry.LastWriteTime = Get-LocalEntryTime $Entry
                $Source = $Entry.Open()
                try {
                    $Target = $DeltaEntry.Open()
                    try {
                        $Source.CopyTo($Target)
                    } finally {
                        $Target.Dispose()
                    }
                } finally {
                    $Source.Dispose()
                }
            }

            $Deleted = @(
                $BaselineEntries.Keys |
                    Where-Object { -not $NewNames.Contains($_) } |
                    Sort-Object
            )
        } finally {
            $DeltaArchive.Dispose()
            $DeltaStream.Dispose()
            $NewArchive.Dispose()
            $BaselineArchive.Dispose()
        }

        [System.IO.File]::WriteAllLines($DeleteListPath, [string[]] $Deleted)

        $GeneratedAt = [System.TimeZoneInfo]::ConvertTime([System.DateTimeOffset]::UtcNow, $script:PackageTimeZone)
        $Info = @(
            "incremental package: ${Stem}-incremental.zip"
            "current commit: ${Commit}"
            "current branch: ${Branch}"
            "baseline artifact: $($Baseline.name)"
            "baseline run: $($Baseline.workflow_run.id)"
            "baseline commit: ${BaselineSha}"
            "baseline branch: ${BaselineBranch}"
            "baseline package: $($BaselinePackage.Name)"
            "changed files: $($Changed.Count)"
            "deleted files: $($Deleted.Count)"
            "generated: $($GeneratedAt.ToString('yyyy-MM-ddTHH:mm:sszzz'))"
            ''
            'Apply: extract this archive over the previous full package directory,'
            'then delete the paths listed in incremental-delete.txt.'
        )
        [System.IO.File]::WriteAllLines($InfoPath, [string[]] $Info)

        Log-Information "baseline package: $($BaselinePackage.Name)"
        Log-Information "changed files: $($Changed.Count), deleted files: $($Deleted.Count)"
        Log-Information "incremental archive: $DeltaPath"

        Write-StepSummary @(
            '### Incremental package 🧩'
            ''
            "| Field | Value |"
            "| --- | --- |"
            "| Current commit | ``${Commit}`` |"
            "| Baseline artifact | ``$($Baseline.name)`` |"
            "| Baseline commit | ``${BaselineSha}`` |"
            "| Changed files | $($Changed.Count) |"
            "| Deleted files | $($Deleted.Count) |"
        )
    } finally {
        if ( Test-Path $TempRoot ) {
            Remove-Item -Path $TempRoot -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

Build-IncrementalPackage
