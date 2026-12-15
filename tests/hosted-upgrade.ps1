# Production installer identities. Use only in the manual, disposable GitHub-hosted Windows job.
$ErrorActionPreference = 'Stop'
if (-not $IsWindows -or $env:GITHUB_ACTIONS -cne 'true' -or $env:GITHUB_EVENT_NAME -cne 'workflow_dispatch' -or
    $env:XENON_UPGRADE_RUNNER -cne 'github-hosted' -or $env:GITHUB_REPOSITORY -cne 'Xero-05/xenon-browser') {
  throw 'The upgrade check requires the manual GitHub-hosted Windows job.'
}
. (Join-Path $PSScriptRoot 'fixtures/installer-zone.ps1')
$version = (Get-Content ./VERSION -Raw).Trim()
if ($version -cne '0.1.15') { throw 'Review the pinned upgrade pair before testing another version.' }
$app = Join-Path $env:LOCALAPPDATA 'Programs\Xenon Browser'
$profile = Join-Path $env:LOCALAPPDATA 'Xenon Browser'
$installerKey = 'HKCU:\Software\Xenon Browser\Installer'
$uninstallKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\{C0D7CF52-A672-4B76-82E4-BE1664F9D305}_is1'
foreach ($path in @($app, $profile, $installerKey, $uninstallKey, 'HKCU:\Software\Classes\XenonURL')) {
  if (Test-Path -LiteralPath $path) { throw 'Expected a fresh runner without Xenon data or registration.' }
}
$old = Join-Path $env:RUNNER_TEMP 'Xenon-0.1.14-windows-x64-setup-unsigned.exe'
$new = (Get-Item -LiteralPath "./dist/Xenon-$version-windows-x64-setup-unsigned.exe").FullName
$expected = (Get-Content -LiteralPath "$new.sha256" -Raw).Split(' ')[0]
if ((Get-FileHash -LiteralPath $new).Hash -ne $expected) { throw 'Candidate checksum mismatch.' }
Invoke-WebRequest -Uri 'https://github.com/Xero-05/xenon-browser/releases/download/v0.1.14/Xenon-0.1.14-windows-x64-setup-unsigned.exe' -OutFile $old
if ((Get-Item -LiteralPath $old).Length -ne 206631063 -or
    (Get-FileHash -LiteralPath $old).Hash -ne 'ab6d2ae7d5ce764c1105dd4216e4ffd036c3f1220892d1a3651c0320cb930d6b') {
  throw 'Previous release checksum or size mismatch.'
}

function Install-HostedCandidate([string]$File, [string]$Release) {
  Assert-InstallerFixtureLocation $File
  $setup = Start-Process -FilePath $File -ArgumentList '/VERYSILENT','/SUPPRESSMSGBOXES','/NORESTART','/SP-' -PassThru -WindowStyle Hidden
  if (-not $setup.WaitForExit(120000) -or $setup.ExitCode -ne 0) { throw "Setup failed for $Release." }
  if ((Get-ItemPropertyValue -LiteralPath $installerKey -Name ReleaseVersion) -cne $Release -or
      (Get-ItemPropertyValue -LiteralPath $uninstallKey -Name 'Inno Setup: App Path') -ne $app) {
    throw 'Installed version or registration path mismatch.'
  }
  $manifest = Get-Content -LiteralPath (Join-Path $app 'release-manifest.json') -Raw | ConvertFrom-Json
  if ($manifest.version -cne $Release -or -not $manifest.files.Count) { throw 'Unexpected installed manifest.' }
  foreach ($item in $manifest.files) {
    $target = Join-Path $app $item.path
    if ((Get-FileHash -LiteralPath $target).Hash -ne $item.sha256) { throw "Installed file mismatch for $Release." }
  }
  Write-Host "Verified registration and $($manifest.files.Count) installed files for $Release."
  return $manifest
}

function Test-InstalledStartup([string]$Release) {
  $pipe = 'xenon-upgrade-' + [guid]::NewGuid().ToString('N')
  # Use the default profile on this blank VM. Close only the process just started.
  $browser = Start-Process -FilePath (Join-Path $app 'Xenon.exe') -ArgumentList "--broker-pipe=$pipe" -PassThru -WindowStyle Hidden
  $deadline = [datetime]::UtcNow.AddSeconds(45)
  do {
    Start-Sleep -Milliseconds 250
    $browser.Refresh()
    if ($browser.HasExited -or [datetime]::UtcNow -gt $deadline) { throw "Startup failed for $Release." }
  } until ($browser.MainWindowHandle -ne 0)
  $client = [IO.Pipes.NamedPipeClientStream]::new('.', $pipe, [IO.Pipes.PipeDirection]::InOut)
  try { $client.Connect(15000) } finally { $client.Dispose() }
  if (-not $browser.CloseMainWindow() -or -not $browser.WaitForExit(30000) -or $browser.ExitCode -ne 0) {
    throw "Could not close the installed $Release browser normally."
  }
  Write-Host "Verified startup and normal exit for $Release."
}

$previous = Install-HostedCandidate $old '0.1.14'
[IO.Directory]::CreateDirectory($profile) | Out-Null
$settings = Join-Path $profile 'ui-settings.json'
[IO.File]::WriteAllText($settings, '{"version":1,"introductionCompleted":true,"automaticUpdateChecks":false}')
Test-InstalledStartup '0.1.14'
$before = (Get-FileHash -LiteralPath $settings).Hash
$marker = Join-Path $profile 'synthetic-upgrade-marker'
[IO.File]::WriteAllText($marker, 'retain')
$current = Install-HostedCandidate $new $version
if ((Get-FileHash -LiteralPath $settings).Hash -ne $before -or [IO.File]::ReadAllText($marker) -cne 'retain') {
  throw 'Setup changed the synthetic profile.'
}
$obsolete = @($previous.files | Where-Object { $_.path -notin $current.files.path -and (Test-Path -LiteralPath (Join-Path $app $_.path)) })
if ($obsolete.Count) { Write-Warning "Old payload files still present after upgrade: $($obsolete.path -join ', ')" }
Test-InstalledStartup $version
if ([IO.File]::ReadAllText($marker) -cne 'retain' -or (Get-Content -LiteralPath $settings -Raw | ConvertFrom-Json).automaticUpdateChecks -ne $false) {
  throw 'The upgraded browser failed to retain synthetic profile settings.'
}
Write-Host 'Verified 0.1.14 upgrade, installed startup and synthetic profile retention.'
