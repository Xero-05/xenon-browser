# Exercise native controls on one synthetic functional fixture. No clipboard,
# real configuration, keyboard input or production test endpoint is involved.
param(
  [Parameter(Mandatory)][int]$BrowserPid,
  [Parameter(Mandatory)][ValidatePattern('^functional-improvements-\d+-[a-f0-9]{8}$')][string]$Run,
  [Parameter(Mandatory)][ValidateSet('setup','approve','activity')][string]$Action,
  [ValidatePattern('^[a-f0-9]{12}$')][string]$Code
)
$ErrorActionPreference = 'Stop'
$profile = Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) ".cache/$Run"
$process = Get-CimInstance Win32_Process -Filter "ProcessId=$BrowserPid AND Name='Xenon.exe'"
if (!$process -or !$process.CommandLine.Contains("--user-data-dir=$profile") -or
    !(Test-Path -LiteralPath (Join-Path $profile 'SYNTHETIC_TEST_PROFILE'))) { throw 'Wrong synthetic fixture' }
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class AgentControls {
  public delegate bool Visit(IntPtr window, IntPtr data);
  [DllImport("user32.dll")] static extern bool EnumWindows(Visit visit, IntPtr data);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern IntPtr GetDlgItem(IntPtr h, int id);
  [DllImport("user32.dll")] public static extern bool IsWindowEnabled(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr SendMessageW(IntPtr h,uint m,IntPtr w,IntPtr l);
  [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern IntPtr SendMessageW(IntPtr h,uint m,IntPtr w,StringBuilder l);
  public static IntPtr Find(uint pid, string kind) {
    IntPtr result=IntPtr.Zero;
    EnumWindows((h,d)=>{uint p;GetWindowThreadProcessId(h,out p);
      if(p!=pid)return true;
      var s=new StringBuilder(100); GetClassNameW(h,s,s.Capacity);
      if(s.ToString()!=kind)return true;
      result=h;return false;},IntPtr.Zero);
    return result;
  }
  public static string Read(IntPtr h) {
    var s=new StringBuilder(4096); SendMessageW(h,13,(IntPtr)s.Capacity,s);return s.ToString();
  }
}
'@
$panel = [AgentControls]::Find($BrowserPid,'XenonControlCenter')
$shell = [AgentControls]::Find($BrowserPid,'XenonBrowserShell')
if (!$panel.ToInt64() -or !$shell.ToInt64()) { throw 'Fixture native windows missing' }
function Get-AgentControl([int]$Id) {
  $item = [AgentControls]::GetDlgItem($panel,$Id)
  if (!$item.ToInt64()) { throw "Missing item $Id" }
  return $item
}
function Invoke-AgentControl([int]$Id) {
  $item = Get-AgentControl $Id
  if (![AgentControls]::IsWindowVisible($item) -or ![AgentControls]::IsWindowEnabled($item)) { throw "Unavailable item $Id" }
  [void][AgentControls]::SendMessageW($item,0xF5,[IntPtr]::Zero,[IntPtr]::Zero)
}
if ($Action -eq 'setup') {
  [void][AgentControls]::SendMessageW($shell,0x0111,[IntPtr]2006,[IntPtr]::Zero)
  Invoke-AgentControl 210
  if ([AgentControls]::SendMessageW((Get-AgentControl 212),0x188,[IntPtr]::Zero,[IntPtr]::Zero).ToInt64() -ne 0) { throw 'Expected read-only default' }
  $command = [AgentControls]::Read((Get-AgentControl 214))
  if ($command -notmatch "pair --name 'Xenon host ([a-f0-9]{12})'" -or !$command.Contains('--format json') -or !$command.Contains($Run)) { throw 'Unexpected generated command' }
  Write-Output $Matches[1]
} elseif ($Action -eq 'approve') {
  if (!$Code) { throw 'Missing setup code' }
  for ($i=0; $i -lt 100 -and ![AgentControls]::IsWindowEnabled((Get-AgentControl 216)); $i++) { Start-Sleep -Milliseconds 100 }
  if (![AgentControls]::Read((Get-AgentControl 213)).Contains("Xenon host $Code")) { throw 'Unexpected pairing request' }
  Invoke-AgentControl 216
  if (![AgentControls]::IsWindowEnabled((Get-AgentControl 219))) { throw 'Wizard did not advance' }
} else {
  Invoke-AgentControl 200
  foreach($id in 202,205) {
    if ([AgentControls]::SendMessageW((Get-AgentControl $id),0x18B,[IntPtr]::Zero,[IntPtr]::Zero).ToInt64() -lt 1) { throw "No activity in $id" }
  }
  Invoke-AgentControl 203
  [void][AgentControls]::SendMessageW($panel,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
}
