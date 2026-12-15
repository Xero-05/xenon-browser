# -RequireReleaseEngine fails unless the engine is the one releases ship (see docs/BUILD.md).
param([switch]$CoreOnly, [switch]$Test, [int]$Jobs = 4, [string]$CefRoot, [switch]$RequireReleaseEngine)
$ErrorActionPreference = 'Stop'
$taskRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$taskLock = Get-Content -LiteralPath (Join-Path $taskRoot 'dependencies.lock.json') -Raw | ConvertFrom-Json
. (Join-Path $PSScriptRoot 'cef-engine-provenance.ps1')
if (-not $CefRoot) {
  $taskCache = Join-Path $taskRoot 'build/CMakeCache.txt'
  if (Test-Path -LiteralPath $taskCache) {
    $taskConfiguredCef = Select-String -LiteralPath $taskCache -Pattern '^CEF_ROOT:PATH=(.+)$' | Select-Object -First 1
    if ($taskConfiguredCef) { $CefRoot = $taskConfiguredCef.Matches[0].Groups[1].Value }
  }
  # Bootstrap extracts a pinned Xenon engine archive beside the stock distribution.
  if (-not $CefRoot) { $CefRoot = Join-Path $taskRoot $(if (Get-XenonEngineArchivePin -Lock $taskLock) { 'third_party/cef-engine' } else { 'third_party/cef' }) }
}
$CefRoot = [IO.Path]::GetFullPath($CefRoot)
if (-not $CoreOnly) {
  $taskCefVersion = $taskLock.cef.version
  $taskCefHeader = Get-Content -LiteralPath (Join-Path $CefRoot 'include/cef_version.h') -Raw
  if ($taskCefHeader -notmatch ('#define CEF_VERSION "' + [Regex]::Escape($taskCefVersion) + '"')) {
    throw 'The selected complete CEF distribution must match dependencies.lock.json.'
  }
}
$taskVsWhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$taskVs = & $taskVsWhere -latest -products '*' -version '[17,18)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.Component.VC.CMake.Project -property installationPath
if (-not $taskVs) { throw 'Visual Studio 2022 with C++ Build Tools and the Visual Studio CMake component is required.' }
$taskCmake = Join-Path $taskVs 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'
$taskCtest = Join-Path (Split-Path $taskCmake) 'ctest.exe'
if (-not (Test-Path -LiteralPath $taskCmake)) { throw 'Install the Visual Studio CMake component.' }
$taskBuild = Join-Path $taskRoot 'build'
$browserFlag = if ($CoreOnly) { 'OFF' } else { 'ON' }
& $taskCmake -S $taskRoot -B $taskBuild -G 'Visual Studio 17 2022' -A x64 "-DXENON_BUILD_BROWSER=$browserFlag" "-DCEF_ROOT=$CefRoot"
if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed.' }
& $taskCmake --build $taskBuild --config Release --parallel $Jobs
if ($LASTEXITCODE -ne 0) { throw 'Native build failed.' }
if (-not $CoreOnly) {
  # Bind the selected distribution's provenance to the engine copied into the
  # build output, and carry only that manifest into it.
  $taskEngine = Get-XenonEngineProvenance -Directory $CefRoot -Engine (Join-Path $taskBuild 'app/Release/libcef.dll') -Lock $taskLock -Release:$RequireReleaseEngine
  foreach ($taskManifestName in @('xenon-codec-build.json','xenon-engine-build.json')) {
    $taskOutputManifest = Join-Path $taskBuild ('app/Release/' + $taskManifestName)
    if ($taskEngine.Manifest -and (Split-Path -Leaf $taskEngine.Manifest) -eq $taskManifestName) {
      Copy-Item -LiteralPath $taskEngine.Manifest -Destination $taskOutputManifest -Force
    } elseif (Test-Path -LiteralPath $taskOutputManifest) {
      Remove-Item -LiteralPath $taskOutputManifest
    }
  }
  Write-Host "[engine] $($taskEngine.Kind) CEF engine, libcef.dll SHA-256 $($taskEngine.LibcefSha256)"
}
Push-Location $taskRoot
try {
  & npm.cmd run build
  if ($LASTEXITCODE -ne 0) { throw 'MCP adapter build failed.' }
  if ($Test) {
    New-Item -ItemType Directory -Force -Path (Join-Path $taskRoot 'out') | Out-Null
    & $taskCtest --test-dir $taskBuild -C Release --output-on-failure --output-junit (Join-Path $taskRoot 'out/native-tests.xml')
    if ($LASTEXITCODE -ne 0) { throw 'Native tests failed.' }
    & node --test --test-reporter=spec --test-reporter-destination=stdout --test-reporter=junit --test-reporter-destination=out/adapter-tests.xml 'adapter/dist/test/*.test.js'
    if ($LASTEXITCODE -ne 0) { throw 'MCP adapter tests failed.' }
    & node --test --test-reporter=spec --test-reporter-destination=stdout --test-reporter=junit --test-reporter-destination=out/login-capture-tests.xml 'tests/login-capture-tests.mjs'
    if ($LASTEXITCODE -ne 0) { throw 'Login monitor tests failed.' }
    & node --test --test-reporter=spec --test-reporter-destination=stdout --test-reporter=junit --test-reporter-destination=out/human-autofill-tests.xml 'tests/human-autofill-tests.mjs'
    if ($LASTEXITCODE -ne 0) { throw 'Human autofill tests failed.' }
    & node --test --test-reporter=spec --test-reporter-destination=stdout --test-reporter=junit --test-reporter-destination=out/protected-login-tests.xml 'tests/protected-login-tests.mjs'
    if ($LASTEXITCODE -ne 0) { throw 'Protected login tests failed.' }
    & node --test --test-reporter=spec --test-reporter-destination=stdout --test-reporter=junit --test-reporter-destination=out/form-fill-tests.xml 'tests/form-fill-tests.mjs'
    if ($LASTEXITCODE -ne 0) { throw 'Form fill tests failed.' }
    & node --test --test-reporter=spec --test-reporter-destination=stdout --test-reporter=junit --test-reporter-destination=out/passkey-guard-tests.xml 'tests/passkey-guard-tests.mjs'
    if ($LASTEXITCODE -ne 0) { throw 'Passkey guard tests failed.' }
    if (-not $CoreOnly) {
      & node tests/branding-resources.mjs --cef-root $CefRoot
      if ($LASTEXITCODE -ne 0) { throw 'Bootstrap branding integrity failed.' }
    }
  }
} finally { Pop-Location }
