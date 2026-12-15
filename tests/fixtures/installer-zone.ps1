# ShellExecute can request publisher confirmation for every unsigned fixture
# on an Internet-zone volume, even when Inno runs silently. Detect it before
# starting setup. Do not change zone metadata or Windows security settings.
function Assert-InstallerFixtureLocation([string]$Executable) {
  $previous = $env:XENON_FIXTURE_ZONE_CHECK
  try {
    $env:XENON_FIXTURE_ZONE_CHECK = (Get-Item -LiteralPath $Executable -ErrorAction Stop).FullName
    # Windows PowerShell exposes .NET Framework's URL security zone mapping.
    $zone = & "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command '[Security.Policy.Zone]::CreateFromUrl(([uri]$env:XENON_FIXTURE_ZONE_CHECK).AbsoluteUri).SecurityZone.ToString()'
    if ($LASTEXITCODE -ne 0 -or $zone -isnot [string] -or $zone -cne 'MyComputer') {
      throw 'Windows did not classify this unsigned test fixture as local. No fixture was started. Use the isolated Windows CI job for installer lifecycle tests.'
    }
  } finally { $env:XENON_FIXTURE_ZONE_CHECK = $previous }
}
