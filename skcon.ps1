# Sends commands to a game running the skcon bridge and prints the replies.
#
#   .\skcon.ps1 -Dir <folder of the game's SK INI> 'TargetFPS 30' 'OSD.Show'
#   .\skcon.ps1 -Dir <folder> -Probe      # which names in names.txt exist, with type/value
#   .\skcon.ps1 -Dir <folder> '!info mem' # look a name up without running it
#
# A bare COMMAND name (e.g. GetUpdate) is executed, not queried. Use !info.
[CmdletBinding(PositionalBinding=$false, DefaultParameterSetName='Run')]
param(
  [Parameter(Mandatory)] [string] $Dir,
  [int] $TimeoutSec = 10,
  [Parameter(Mandatory, ParameterSetName='Probe')] [switch] $Probe,
  [Parameter(Mandatory, ParameterSetName='Run', ValueFromRemainingArguments)] [string[]] $Command
)
if ($Probe) {
  $Command = Get-Content (Join-Path $PSScriptRoot 'names.txt') | Where-Object { $_ } | ForEach-Object { "!info $_" }
}

$in  = Join-Path $Dir 'skcon.in.txt'
$out = Join-Path $Dir 'skcon.out.txt'
$tmp = Join-Path $Dir 'skcon.tmp.txt'

if (Test-Path -LiteralPath $in) { throw "A batch is already pending in $in (is the game running with the bridge?)" }
$before = if (Test-Path -LiteralPath $out) { @(Get-Content -LiteralPath $out).Count } else { 0 }

# Write then rename, so the bridge never reads a half-written batch
[IO.File]::WriteAllText($tmp, ($Command -join "`n") + "`n")
Move-Item -LiteralPath $tmp -Destination $in

$end = (Get-Date).AddSeconds($TimeoutSec)
while ((Get-Date) -lt $end) {
  Start-Sleep -Milliseconds 100
  if (Test-Path -LiteralPath $out) {
    $new = @(Get-Content -LiteralPath $out | Select-Object -Skip $before)
    if ($new -contains '--end--') { $new | Where-Object { $_ -ne '--end--' }; return }
  }
}
Remove-Item -LiteralPath $in -ErrorAction SilentlyContinue
throw "No reply within $TimeoutSec s"
