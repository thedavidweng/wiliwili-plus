
$ErrorActionPreference = "Stop"
$workDir = $PSScriptRoot

& (Join-Path $workDir "prepare-uwp-deps.ps1")
if ($LASTEXITCODE -ne 0) { Write-Error "prepare-uwp-deps.ps1 failed"; exit 1 }

Set-Location $workDir

# update build version
if ($env:VERSION_BUILD_NUMBER) {
    $appxManifestPath = Convert-Path ".\wiliwili-uwp\package.appxManifest"
    [xml]$manifest = Get-Content -Path $appxManifestPath
    $version = $manifest.Package.Identity.Version
    $versionParts = $version -split '\.'
    if ($versionParts.Length -eq 4) {
        $versionParts[3] = $env:VERSION_BUILD_NUMBER
        $manifest.Package.Identity.Version = $versionParts -join "."
    }
    else {
        Write-Error "Version format error: $version"
        exit 1
    }
    Write-Host "package new version: $($manifest.Package.Identity.Version)"
    $manifest.Save($appxManifestPath)
}

$cmakeArgs = @("--preset=uwp-release")
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsVer = (& $vswhere -latest -products * -property installationVersion | Select-Object -First 1)
    Write-Host "Detected Visual Studio installationVersion: $vsVer"
    if ($vsVer -match '^18\.') {
        $cmakeArgs += @("-G", "Visual Studio 18 2026")
    } elseif ($vsVer -match '^17\.') {
        $cmakeArgs += @("-G", "Visual Studio 17 2022")
    }
}

Write-Host "Running cmake $($cmakeArgs -join ' ')..."
& cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { Write-Error "cmake failed"; exit 1 }

Write-Host "Running msbuild..."
& msbuild build\wiliwili-uwp.vcxproj /m /p:configuration="release" /p:platform="x64" /p:AppxBundlePlatforms="x64" /p:UapAppxPackageBuildMode="SideloadOnly" /p:PackageOptionalProjectsInIdeBuilds=False
if ($LASTEXITCODE -ne 0) { Write-Error "msbuild failed"; exit 1 }

Write-Host "Build completed successfully."
