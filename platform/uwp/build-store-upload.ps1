# Produces an unsigned MSBuild UWP Store upload container (.msixupload / .appxupload); never submits it.
# Identity values are public Partner Center Product identity fields, not account credentials.
[CmdletBinding()]
param(
    [string]$IdentityName,
    [string]$IdentityPublisher,
    [string]$PublisherDisplayName,
    [string]$StoreAssociationPath,
    [switch]$DevelopmentIdentityDraft,
    [string]$Version,
    [string]$DisplayName = 'wiliwili-plus',
    [string[]]$ExcludeCapabilities = @(),
    [string]$MSBuildPath,
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'artifacts\StoreUpload'),
    [switch]$Msix,
    [switch]$LegacyAppx,
    [switch]$PrepareOnly
)

$ErrorActionPreference = 'Stop'
$workspace = [IO.Path]::GetFullPath($PSScriptRoot).TrimEnd('\', '/')
$workspacePrefix = $workspace + [IO.Path]::DirectorySeparatorChar

if ($Msix -and $LegacyAppx) {
    throw 'Specify at most one of -Msix or -LegacyAppx.'
}

function Assert-WorkspaceOutput {
    param([string]$Path)
    if (-not [IO.Path]::IsPathRooted($Path)) {
        $Path = Join-Path $workspace $Path
    }
    $fullPath = [IO.Path]::GetFullPath($Path).TrimEnd('\', '/')
    if (-not $fullPath.StartsWith($workspacePrefix, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Store build outputs must be in a subdirectory of platform/uwp/.'
    }
    $current = $fullPath
    while ($current -and $current.StartsWith($workspacePrefix, [StringComparison]::OrdinalIgnoreCase)) {
        if ((Test-Path -LiteralPath $current) -and
            ((Get-Item -LiteralPath $current -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Store build output cannot traverse a link/junction: $current"
        }
        $current = [IO.Path]::GetDirectoryName($current)
    }
    return $fullPath
}

function Read-SafeXml {
    param([string]$Path)
    $settings = [Xml.XmlReaderSettings]::new()
    $settings.DtdProcessing = [Xml.DtdProcessing]::Prohibit
    $settings.XmlResolver = $null
    $settings.MaxCharactersInDocument = 2MB
    $reader = [Xml.XmlReader]::Create($Path, $settings)
    $document = [Xml.XmlDocument]::new()
    $document.XmlResolver = $null
    try {
        $document.Load($reader)
        return $document
    }
    finally {
        $reader.Dispose()
    }
}

$sourceManifestPath = Join-Path $workspace 'wiliwili-uwp\package.appxManifest'
$manifest = Read-SafeXml $sourceManifestPath

if ([string]::IsNullOrEmpty($Version)) {
    $Version = [string]$manifest.Package.Identity.Version
}
$quad = $null
if (-not [Version]::TryParse($Version, [ref]$quad) -or $Version -notmatch '^\d+\.\d+\.\d+\.0$' -or
    $quad.Major -lt 1 -or $quad.Major -gt 65535 -or $quad.Minor -gt 65535 -or $quad.Build -gt 65535) {
    throw 'Store UWP version must be Major.Minor.Build.0; Major is 1..65535 and other components are 0..65535.'
}
if ([string]::IsNullOrWhiteSpace($DisplayName)) {
    throw 'DisplayName cannot be empty.'
}

if ($StoreAssociationPath) {
    if ($IdentityName -or $IdentityPublisher -or $PublisherDisplayName -or $DevelopmentIdentityDraft) {
        throw 'Supply StoreAssociationPath or the three identity values or DevelopmentIdentityDraft, not a mixture.'
    }
    $association = Read-SafeXml (Resolve-Path -LiteralPath $StoreAssociationPath).Path
    $identityNode = $association.SelectSingleNode('//*[local-name()="MainPackageIdentityName"]')
    $publisherNode = $association.SelectSingleNode('/*/*[local-name()="Publisher"]')
    $displayNode = $association.SelectSingleNode('/*/*[local-name()="PublisherDisplayName"]')
    if (-not $identityNode -or -not $publisherNode -or -not $displayNode) {
        throw 'Association XML must contain MainPackageIdentityName, Publisher and PublisherDisplayName.'
    }
    $IdentityName = $identityNode.InnerText
    $IdentityPublisher = $publisherNode.InnerText
    $PublisherDisplayName = $displayNode.InnerText
}

if ($DevelopmentIdentityDraft) {
    if ($IdentityName -or $IdentityPublisher -or $PublisherDisplayName) {
        throw 'Draft mode must use only the existing development identity.'
    }
    $IdentityName = [string]$manifest.Package.Identity.Name
    $IdentityPublisher = [string]$manifest.Package.Identity.Publisher
    $PublisherDisplayName = [string]$manifest.Package.Properties.PublisherDisplayName
    Write-Warning 'DEVELOPMENT IDENTITY DRAFT: valid upload container format, but NOT READY for Partner Center. Rebuild with the three assigned Product identity values.'
} elseif ([string]::IsNullOrWhiteSpace($IdentityName) -or
          [string]::IsNullOrWhiteSpace($IdentityPublisher) -or
          [string]::IsNullOrWhiteSpace($PublisherDisplayName)) {
    throw 'Provide Partner Center Package/Identity/Name, Package/Identity/Publisher and Package/Properties/PublisherDisplayName, or StoreAssociationPath. Use -DevelopmentIdentityDraft only for draft container testing.'
} elseif ($IdentityName -eq 'B02DDE91-A1D1-48FB-9EBA-2259161BD7A4' -or $IdentityPublisher -eq 'CN=CMake Test Cert') {
    throw 'Development identity is not valid for a final Store upload. Pass -DevelopmentIdentityDraft for draft testing.'
}

$output = Assert-WorkspaceOutput $OutputDirectory
$runDirectory = Assert-WorkspaceOutput (Join-Path $output ('run-' + [Guid]::NewGuid().ToString('N')))
[void][IO.Directory]::CreateDirectory($runDirectory)

$stagedDir = Assert-WorkspaceOutput (Join-Path $workspace 'build-store\staged')
[void][IO.Directory]::CreateDirectory($stagedDir)
$stagedManifestPath = Join-Path $stagedDir 'Package.appxmanifest'

$manifest.Package.Identity.SetAttribute('Name', $IdentityName)
$manifest.Package.Identity.SetAttribute('Publisher', $IdentityPublisher)
$manifest.Package.Identity.SetAttribute('Version', $Version)
$manifest.Package.Properties.DisplayName = $DisplayName
$manifest.Package.Properties.PublisherDisplayName = $PublisherDisplayName
foreach ($visual in $manifest.SelectNodes('//*[local-name()="VisualElements"]')) {
    $visual.SetAttribute('DisplayName', $DisplayName)
}

$normalizedExcludes = @($ExcludeCapabilities | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | ForEach-Object { $_.Trim() })
if ($normalizedExcludes.Count -gt 0) {
    $capabilitiesNode = $manifest.SelectSingleNode('//*[local-name()="Capabilities"]')
    if ($capabilitiesNode) {
        foreach ($capNode in @($capabilitiesNode.SelectNodes('*[@Name]'))) {
            if ($normalizedExcludes -contains $capNode.GetAttribute('Name')) {
                [void]$capabilitiesNode.RemoveChild($capNode)
            }
        }
    }
}

$utf8NoBom = [Text.UTF8Encoding]::new($false)
$writerSettings = [Xml.XmlWriterSettings]::new()
$writerSettings.Encoding = $utf8NoBom
$writerSettings.Indent = $true
$writer = [Xml.XmlWriter]::Create($stagedManifestPath, $writerSettings)
try {
    $manifest.Save($writer)
}
finally {
    $writer.Dispose()
}

$useMsix = -not $LegacyAppx
$packagesDir = Join-Path $runDirectory 'AppPackages'
$logFile = Join-Path $runDirectory 'build-store-upload.log'

$generator = $null
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path -LiteralPath $vswhere) {
    $vsVer = (& $vswhere -latest -products * -property installationVersion | Select-Object -First 1)
    if ($vsVer -match '^18\.') {
        $generator = 'Visual Studio 18 2026'
    } elseif ($vsVer -match '^17\.') {
        $generator = 'Visual Studio 17 2022'
    }
    if (-not $MSBuildPath) {
        $MSBuildPath = (& $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1)
    }
}
if (-not $MSBuildPath) {
    $cmd = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($cmd) { $MSBuildPath = $cmd.Source }
}

$cmakeArgs = @(
    '--preset=uwp-store-release'
)
if ($generator) {
    $cmakeArgs += @('-G', $generator)
}
$cmakeArgs += @(
    ("-DUWP_MANIFEST_PATH=$stagedManifestPath"),
    '-DUWP_STORE_UPLOAD=ON',
    ("-DUWP_VERSION_MAJOR=$($quad.Major)"),
    ("-DUWP_VERSION_MINOR=$($quad.Minor)"),
    ("-DUWP_VERSION_REVISION=$($quad.Build)")
)

$msbuildArgs = @(
    (Join-Path $workspace 'build-store\wiliwili-uwp.vcxproj'),
    '/m', '/nologo', '/v:minimal',
    '/p:Configuration=Release',
    '/p:Platform=x64',
    '/p:GenerateAppxPackageOnBuild=true',
    '/p:UapAppxPackageBuildMode=StoreUpload',
    '/p:AppxBundle=Never',
    '/p:AppxPackageSigningEnabled=false',
    '/p:AppxSymbolPackageEnabled=true',
    '/p:AppxAutoIncrementPackageRevision=false',
    '/p:EnableDirectStoreSubmission=false',
    '/p:PackageOptionalProjectsInIdeBuilds=False',
    ('/p:AppxPackageDir=' + $packagesDir + '\'),
    ('/flp:logfile={0};verbosity=normal;encoding=UTF-8' -f $logFile)
)
if ($useMsix) {
    $msbuildArgs += @('/p:AppxPackageExtension=.msix', '/p:AppxStoreContainerExtension=.msixupload')
}

$plan = [ordered]@{
    DisplayName                   = $DisplayName
    Version                       = $Version
    Architecture                  = 'x64'
    Configuration                 = 'Release'
    IdentityName                  = $IdentityName
    IdentityPublisher             = $IdentityPublisher
    PublisherDisplayName          = $PublisherDisplayName
    ExcludedCapabilities          = $normalizedExcludes
    PartnerCenterIdentityProvided = -not [bool]$DevelopmentIdentityDraft
    SubmissionStatus              = $(if ($DevelopmentIdentityDraft) { 'DEVELOPMENT IDENTITY DRAFT - DO NOT SUBMIT' } else { 'Assigned identity supplied; local validation and Partner Center certification still required' })
    Signing                       = 'Unsigned Store upload; Microsoft Store re-signs after certification.'
    AutomaticSubmission           = $false
    StagedManifest                = $stagedManifestPath
    PackageOutput                 = $packagesDir
    CMakeArguments                = $cmakeArgs
    MSBuildPath                   = $MSBuildPath
    MSBuildArguments              = $msbuildArgs
}

$planPath = Join-Path $runDirectory 'store-build-plan.json'
$plan | ConvertTo-Json -Depth 7 | Set-Content -LiteralPath $planPath -Encoding utf8

if ($PrepareOnly) {
    Write-Output "Store build plan prepared: $planPath"
    return [pscustomobject]@{
        Prepared       = $true
        BuildPlan      = $planPath
        StagedManifest = $stagedManifestPath
    }
}

if (-not $MSBuildPath -or -not (Test-Path -LiteralPath $MSBuildPath -PathType Leaf)) {
    throw 'Visual Studio MSBuild.exe is required; supply -MSBuildPath or install Visual Studio Build Tools.'
}

& (Join-Path $workspace 'prepare-uwp-deps.ps1')
if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) {
    throw 'prepare-uwp-deps.ps1 failed.'
}

Push-Location $workspace
try {
    Write-Host "Running cmake $($cmakeArgs -join ' ')..."
    & cmake @cmakeArgs
    if ($LASTEXITCODE -ne 0) {
        throw "cmake failed ($LASTEXITCODE)."
    }

    Write-Host 'Running MSBuild StoreUpload...'
    & $MSBuildPath @msbuildArgs
    if ($LASTEXITCODE -ne 0) {
        throw "MSBuild StoreUpload failed ($LASTEXITCODE). See $logFile"
    }
}
finally {
    Pop-Location
}

$uploads = @(Get-ChildItem -LiteralPath $packagesDir -Recurse -File | Where-Object Extension -in @('.appxupload', '.msixupload'))
if ($uploads.Count -ne 1) {
    throw "Expected exactly one Store upload generated by this build; found $($uploads.Count) under $packagesDir."
}

$validation = & (Join-Path $workspace 'test-store-upload.ps1') `
    -UploadPath $uploads[0].FullName `
    -IdentityName $IdentityName `
    -IdentityPublisher $IdentityPublisher `
    -PublisherDisplayName $PublisherDisplayName `
    -Version $Version `
    -DisplayName $DisplayName `
    -ForbiddenCapabilities $normalizedExcludes `
    -DevelopmentIdentityDraft:$DevelopmentIdentityDraft

$validation | ConvertTo-Json -Depth 7 | Set-Content -LiteralPath (Join-Path $runDirectory 'store-upload-validation.json') -Encoding utf8

$suffix = if ($DevelopmentIdentityDraft) { '_DEVELOPMENT-IDENTITY-DRAFT' } else { '' }
$finalName = 'wiliwili-plus_{0}_x64{1}{2}' -f $Version, $suffix, $uploads[0].Extension
$finalPath = Assert-WorkspaceOutput (Join-Path $output $finalName)
Copy-Item -LiteralPath $uploads[0].FullName -Destination $finalPath -Force

$validation | Add-Member -NotePropertyName FinalUploadPath -NotePropertyValue $finalPath
$validation | ConvertTo-Json -Depth 7 | Set-Content -LiteralPath ($finalPath + '.validation.json') -Encoding utf8

$shaLine = '{0}  {1}' -f $validation.UploadSha256.ToLowerInvariant(), $finalName
Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS') -Value $shaLine -Encoding utf8

Write-Output "Store upload container: $finalPath"
Write-Output "Build log: $logFile"
if ($DevelopmentIdentityDraft) {
    Write-Warning 'This DEVELOPMENT IDENTITY DRAFT cannot be submitted as the final Store app. Rebuild with the actual Partner Center Product identity fields.'
}
return $validation
