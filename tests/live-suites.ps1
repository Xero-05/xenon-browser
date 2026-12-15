# Run serially after building. Package validation uses the extracted, verified ZIP.
[CmdletBinding(DefaultParameterSetName='Package')]
param(
  [Parameter(Mandatory,ParameterSetName='Package')][ValidateNotNullOrEmpty()][string]$PackageDirectory,
  [Parameter(Mandatory,ParameterSetName='Development')][switch]$Development
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if ($env:XENON_TEST_BUILD_DIR) { throw 'Unset XENON_TEST_BUILD_DIR. The shared suites must all test build/app/Release.' }
$build = Join-Path $root 'build/app/Release'
. (Join-Path $root 'scripts/cef-engine-provenance.ps1')
$lock = Get-Content -LiteralPath (Join-Path $root 'dependencies.lock.json') -Raw | ConvertFrom-Json
$engine = Get-XenonEngineProvenance -Directory $build -Engine (Join-Path $build 'libcef.dll') -Lock $lock
$version = (Get-Content -LiteralPath (Join-Path $root 'VERSION') -Raw).Trim()
$files = [ordered]@{}
foreach ($name in 'Xenon.exe','Xenon.dll','libcef.dll') { $files[$name] = Join-Path $build $name }
if ($engine.Manifest) { $files[(Split-Path -Leaf $engine.Manifest)] = $engine.Manifest }
foreach ($item in Get-ChildItem -LiteralPath (Join-Path $root 'adapter/dist/src') -Filter '*.js' -File) {
  $files['adapter/dist/src/' + $item.Name] = $item.FullName
}
if (!$files.Contains('adapter/dist/src/cli.js')) { throw 'Build the adapter before testing.' }

function Get-LiveHashes {
  $hashes = [ordered]@{}
  foreach ($name in $files.Keys) {
    $hashes[$name] = (Get-FileHash -LiteralPath $files[$name] -Algorithm SHA256).Hash.ToLowerInvariant()
  }
  return $hashes
}
$start = Get-LiveHashes
if ($PSCmdlet.ParameterSetName -eq 'Package') {
  $manifest = Get-Content -LiteralPath (Join-Path $PackageDirectory 'release-manifest.json') -Raw | ConvertFrom-Json
  if ($manifest.version -cne $version) { throw 'Package and checkout versions differ.' }
  foreach ($name in $files.Keys) {
    $matchesForPath = @($manifest.files | Where-Object path -CEQ $name)
    $actual = (Get-FileHash -LiteralPath (Join-Path $PackageDirectory $name) -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($matchesForPath.Count -ne 1 -or $matchesForPath[0].sha256 -cne $start[$name] -or $actual -cne $start[$name]) {
      throw "Packaged $name does not match the build and manifest."
    }
  }
  foreach ($entry in $manifest.files) {
    if ($entry.path -match '^(adapter/dist/src/.*\.js|xenon-(engine|codec)-build\.json)$' -and !$files.Contains($entry.path)) {
      throw "Unexpected package file $($entry.path) absent from the tested build."
    }
  }
}
$cases = @('functional-improvements-integration','integration','batch-integration','visibility-integration',
  'worker-lifecycle-integration','upload-entry-integration','upload-entry-integration --oracle-observation',
  'scroll-container-integration','textarea-fallback-integration','persistence-integration','theme-integration','passkey-integration')
if ($engine.Kind -eq 'codec') { $cases += 'media-integration --windows-codecs' }
if ($engine.Kind -ne 'stock') { $cases += @('media-integration','frame-pacing-integration') }
$results = @()
foreach ($case in $cases) {
  $suite, $options = $case.Split(' ')
  $timer = [Diagnostics.Stopwatch]::StartNew()
  Write-Host "::group::$case"
  $script = Join-Path $PSScriptRoot "$suite.mjs"
  if ($options) { & node $script $options } else { & node $script }
  $results += [pscustomobject]@{ suite=$case; exitCode=$LASTEXITCODE; elapsedMs=$timer.ElapsedMilliseconds }
  Write-Host '::endgroup::'
}
$end = Get-LiveHashes
$unchanged = ($start | ConvertTo-Json -Compress) -ceq ($end | ConvertTo-Json -Compress)
$failed = @($results | Where-Object exitCode -NE 0)
$report = [ordered]@{ version=$version; mode=$PSCmdlet.ParameterSetName; engine=$engine.Kind
  capturedUtc=[DateTime]::UtcNow.ToString('o'); sha256=$start; unchanged=$unchanged; suites=$results
  passed=($unchanged -and $failed.Count -eq 0) }
$path = Join-Path $root ('out/live-suites-' + [Guid]::NewGuid().ToString('N') + '.json')
$report | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $path -Encoding utf8
Write-Host "Live summary: $path"
if (!$unchanged) { throw 'Build files changed during validation.' }
if ($failed.Count) { throw "Live browser suites failed: $($failed.suite -join ', ')" }
