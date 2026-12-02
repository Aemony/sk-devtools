# Tests the memory tools of sk-mcp with a small D3D11 app and a local copy of Special K. Needs no Python.
#
#   .\memory.ps1 -Dll <SpecialK64.dll or SpecialK32.dll> -Work <empty folder> [-Bin <folder with sk-mcp.exe>]
#
# Opens a window. Back SK's global osd.ini up first, and put it back after: SK saves its widget layout there.
param(
  [Parameter(Mandatory)] [string] $Dll,
  [Parameter(Mandatory)] [string] $Work,
  [string] $Bin = (Join-Path $PSScriptRoot '..\..\bin'),
  [string] $Screenshots   # Folder for pictures of the notifications, to look at
)
$ErrorActionPreference = 'Stop'
$script:failures = 0

function Check([string] $what, $ok, $detail = '') {
  if ($ok) { Write-Output "ok    $what" }
  else     { $script:failures++; Write-Output "FAIL  $what  $(if ($detail -is [string]) { $detail } else { $detail | ConvertTo-Json -Depth 8 -Compress })" }
}

Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class SkTest {
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string c, string t);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int l, t, r, b; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
}
'@

$Dll = (Resolve-Path -LiteralPath $Dll).Path
$Bin = (Resolve-Path -LiteralPath $Bin).Path
New-Item -ItemType Directory -Force $Work | Out-Null
$Work = (Resolve-Path -LiteralPath $Work).Path
if (Get-ChildItem -LiteralPath $Work) { throw 'The work folder must be empty' }

$raw = [IO.File]::ReadAllBytes($Dll)
$x64 = [BitConverter]::ToUInt16($raw, [BitConverter]::ToInt32($raw, 60) + 4) -eq 0x8664
$canNotify = [Text.Encoding]::ASCII.GetString($raw).Contains('SKX_CreateNotification')
$raw = $null
$exe = 'skmcptest.exe'

# The app, and another build of it that has everything elsewhere
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs      = & $vswhere -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$arch    = if ($x64) { 'x64' } else { 'x86' }
@"
@set "PATH=$(Split-Path $vswhere);%PATH%"
@call "$vs\VC\Auxiliary\Build\vcvarsall.bat" $arch >nul
@cl /nologo /utf-8 /O2 /MT "$PSScriptRoot\app.cpp" /Fe$exe >nul || exit /b 1
@md other
@cl /nologo /utf-8 /O2 /MT /DOTHER_BUILD "$PSScriptRoot\app.cpp" /Feother\other.exe >nul
"@ | Set-Content -LiteralPath (Join-Path $Work 'b.cmd') -Encoding ascii
Push-Location $Work
& cmd.exe /c (Join-Path $Work 'b.cmd')
if ($LASTEXITCODE) { throw 'The test app does not build' }
Pop-Location
Copy-Item -LiteralPath $Dll (Join-Path $Work 'dxgi.dll')
$pdb = [IO.Path]::ChangeExtension($Dll, '.pdb')
$hasPdb = Test-Path -LiteralPath $pdb
if ($hasPdb) { Copy-Item -LiteralPath $pdb $Work }

Start-Process (Join-Path $Work $exe) -WorkingDirectory $Work
Start-Sleep -Seconds 10
$hwnd = [SkTest]::FindWindowW('skmcptest', [NullString]::Value)
Check 'game runs' ($hwnd -ne [IntPtr]::Zero)
$appId = [uint32]0
[void][SkTest]::GetWindowThreadProcessId($hwnd, [ref] $appId)
$rva = @{}
Get-Content (Join-Path $Work 'skmcptest.txt') | ForEach-Object { $n, $v = $_ -split '='; $rva[$n] = $v }

function Start-Server([string] $level) {
  $i = New-Object Diagnostics.ProcessStartInfo (Join-Path $Bin 'sk-mcp.exe'), "--allow ${level}:$exe"
  $i.UseShellExecute = $false; $i.RedirectStandardInput = $true; $i.RedirectStandardOutput = $true; $i.CreateNoWindow = $true
  $i.StandardOutputEncoding = [Text.Encoding]::UTF8
  $script:server = [Diagnostics.Process]::Start($i)
  $script:id = 0
}

function Invoke-Tool([string] $name, [hashtable] $arguments = @{}) {
  $script:id++
  $q = @{ jsonrpc = '2.0'; id = $script:id; method = 'tools/call'; params = @{ name = $name; arguments = $arguments } } | ConvertTo-Json -Depth 10 -Compress
  $b = [Text.Encoding]::UTF8.GetBytes($q + "`n")
  $script:server.StandardInput.BaseStream.Write($b, 0, $b.Length)
  $script:server.StandardInput.BaseStream.Flush()
  $t = $script:server.StandardOutput.ReadLineAsync()
  if (-not $t.Wait(60000)) { throw "$name did not answer" }
  $r = ($t.Result | ConvertFrom-Json).result
  $v = $r.content[0].text | ConvertFrom-Json
  $v | Add-Member -NotePropertyName failed -NotePropertyValue ([bool]$r.isError) -Force
  $v
}

function Stop-Server { $script:server.StandardInput.Close(); Check 'server ends' $script:server.WaitForExit(10000) }
function Set-State([int] $n) { [void][SkTest]::PostMessageW($hwnd, 0x8001, [IntPtr]$n, [IntPtr]::Zero); Start-Sleep -Milliseconds 400 }
function Read-One([string] $item) { (Invoke-Tool sk_read @{ items = @($item) }).items[0] }

$state = "exe+$($rva.state)"

# Levels
Start-Server observe
$r = Invoke-Tool sk_attach @{ game = $exe }
Check 'attach' (-not $r.failed) $r
$r = Invoke-Tool sk_read @{ items = @($state) };                          Check 'observe cannot read memory' ($r.failed -and $r.error -match 'memory') $r
$r = Invoke-Tool sk_capture @{ label = 'x' };                             Check 'observe cannot capture' $r.failed $r
$r = Invoke-Tool sk_code @{ action = 'refs'; at = $state };               Check 'observe cannot read code' $r.failed $r
$r = Invoke-Tool sk_signature @{ at = $state };                           Check 'observe cannot make signatures' $r.failed $r
$r = Invoke-Tool sk_stacks;                                               Check 'observe cannot read stacks' $r.failed $r
$r = Invoke-Tool sk_input;                                                Check 'observe cannot read input' $r.failed $r
$r = Invoke-Tool sk_notify @{ text = 'Hello'; seconds = 10 }
if ($canNotify) { Check 'observe can notify' ($r.result -eq 'shown') $r }
else            { Check 'says that this Special K cannot notify' ($r.failed -and $r.error -match 'does not export') $r }
Stop-Server

Start-Server memory
$r = Invoke-Tool sk_attach @{ game = $exe; level = 'memory' };            Check 'attach (memory)' ($r.level -eq 'memory') $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '1' }) }; Check 'memory cannot write' ($r.failed -and $r.error -match 'full') $r
$r = Invoke-Tool sk_set @{ name = 'TargetFPS'; value = '30' };            Check 'memory cannot change settings' $r.failed $r

# Reading
Check 'u32'            ((Read-One "${state}:u32").value -eq 0) (Read-One "${state}:u32")
Check 'f32'            ((Read-One "exe+$($rva.real):f32").value -eq 1.5)
Check 'i8, negative'   ((Read-One "exe+$($rva.bytes):i8").value -eq -1)
Check 'f64'            ((Read-One "exe+$($rva.dbl):f64").value -eq 2.25)
Check 'u64'            ((Read-One "exe+$($rva.big):u64").value -eq 0x1122334455667788)
Check 'array'          (((Read-One "exe+$($rva.array):u16:4").values -join ',') -eq '10,20,30,40')
Check 'pointer chain'  ((Read-One "[exe+$($rva.pointer)]+4:u32").value -eq 4242)
Check 'double chain'   ((Read-One "[[exe+$($rva.pointer2)]]+4:u32").value -eq 4242)
Check 'ptr type'       ((Read-One "exe+$($rva.pointer):ptr").value -eq "exe+0x$($rva.object)") (Read-One "exe+$($rva.pointer):ptr")
Check 'MZ'             ((Read-One 'exe:u16').value -eq 0x5A4D)
Check 'sk'             ((Read-One 'sk:u16').value -eq 0x5A4D)
Check 'sk by name'     ((Read-One 'dxgi.dll:u16').at -match 'dxgi.dll\+0x0')
Check 'spaces, 0x, -'  ((Read-One "exe + 0x$($rva.object) + 8 - 4 :u32").value -eq 4242) (Read-One "exe + 0x$($rva.object) + 8 - 4 :u32")
Check 'bad address'    ((Read-One 'ffff0:u32').error -eq 'Not readable') (Read-One 'ffff0:u32')
Check 'bad syntax'     ((Read-One '[exe+10:u32').error)
Check 'unknown module' ((Read-One 'nothere.dll+10:u32').error -match 'No module')
Check 'unknown type'   ((Read-One "${state}:u33").error -match 'Unknown type')
$r = Invoke-Tool sk_read @{ items = @("${state}:u32", 'nothere+1:u32') };  Check 'one bad item does not fail the rest' (-not $r.failed -and $null -ne $r.items[0].value) $r

# Capture and diff
foreach ($s in 0, 7, 0, 7, 9) { Set-State $s; [void](Invoke-Tool sk_capture @{ label = "s$s"; interval_ms = 60 }) }
$r = Invoke-Tool sk_capture @{ action = 'list' };                         Check 'captures listed' ($r.captures.Count -eq 3 -and $r.captures[0].samples -eq 6) $r
$r = Invoke-Tool sk_diff @{ groups = @(@(, 's0'), @(, 's7')); limit = 400 }
$hit = $r.list | Where-Object { $_.at -eq "exe+0x$($rva.state)" }
Check 'diff finds the state' ($hit -and $hit.values[0] -eq 0 -and $hit.values[1] -eq 7 -and $hit.other_labels.s9 -eq 9) $r
Check 'diff counts code references' ($hit.code_refs -ge 2) $hit
Check 'diff leaves out the counter' (-not $r.failed -and -not ($r.list | Where-Object { $_.at -eq "exe+0x$($rva.counter)" }))
$r = Invoke-Tool sk_diff @{ groups = @(@('s0', 's9'), @(, 's7')); limit = 400 }
Check 'one value per group' (-not $r.failed -and -not ($r.list | Where-Object { $_.at -eq "exe+0x$($rva.state)" })) $r
$r = Invoke-Tool sk_diff @{ groups = @(@(, 's0'), @(, 's7')); small = $true; referenced = $true; limit = 5 }
Check 'the state is among the first with filters' ($r.list | Where-Object { $_.at -eq "exe+0x$($rva.state)" }) $r
$r = Invoke-Tool sk_diff @{ groups = @(@(, 's0'), @(, 'nope')) };          Check 'unknown label' ($r.failed -and $r.error -match 'Nothing was captured') $r
$r = Invoke-Tool sk_diff @{ groups = @(@(, 's0'), @(, 's0')) };            Check 'label in two groups' ($r.failed -and $r.error -match 'two groups') $r

# By key: F24 is on no keyboard
$r = Invoke-Tool sk_capture @{ action = 'arm'; keys = @{ 'ctrl+F24' = 'bykey' }; samples = 1 }; Check 'arm' ($r.armed_keys.'ctrl+F24' -eq 'bykey') $r
foreach ($k in @(0x11, 0), @(0x87, 0), @(0x87, 2), @(0x11, 2)) { [SkTest]::keybd_event($k[0], 0, $k[1], [UIntPtr]::Zero); Start-Sleep -Milliseconds 120 }
Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_capture @{ action = 'disarm' };                       Check 'key captures once' (($r.captures | Where-Object { $_.label -eq 'bykey' }).samples -eq 1) $r
$r = Invoke-Tool sk_capture @{ action = 'arm'; keys = @{ 'A' = 'x' } };   Check 'ordinary keys refused' $r.failed $r
$r = Invoke-Tool sk_capture @{ action = 'clear' };                        Check 'cleared' (-not $r.captures) $r

# Guide
function Send-Key([int[]] $keys) {
  foreach ($k in $keys) { [SkTest]::keybd_event($k, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 60 }
  [array]::Reverse($keys)
  foreach ($k in $keys) { [SkTest]::keybd_event($k, 0, 2, [UIntPtr]::Zero); Start-Sleep -Milliseconds 60 }
  Start-Sleep -Milliseconds 1200
}
function Save-Picture([string] $name) {
  if (-not $Screenshots) { return }
  Add-Type -AssemblyName System.Drawing
  New-Item -ItemType Directory -Force $Screenshots | Out-Null
  [void][SkTest]::SetWindowPos($hwnd, [IntPtr](-1), 0, 0, 0, 0, 0x43)
  Start-Sleep -Milliseconds 700
  $o = New-Object SkTest+RECT
  [void][SkTest]::GetWindowRect($hwnd, [ref] $o)
  $bmp = New-Object Drawing.Bitmap ($o.r - $o.l), ($o.b - $o.t)
  $g = [Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($o.l, $o.t, 0, 0, $bmp.Size)
  $bmp.Save((Join-Path $Screenshots "$name.png"))
  $g.Dispose(); $bmp.Dispose()
}
$steps = @(@{ text = 'Go to the main menu'; key = 'ctrl+F24'; label = 'menu'; times = 2 }, @{ text = 'Start a game'; key = 'ctrl+F23'; label = 'game' })
$r = Invoke-Tool sk_capture @{ action = 'guide'; steps = $steps; samples = 1 }
Check 'guide starts' (-not $r.failed -and $r.guide.step -eq 1 -and $r.guide.of -eq 2) $r
if ($canNotify) { Check 'guide is shown' ($r.notification -eq 'shown') $r } else { Check 'guide says that it is not shown' ($r.notification -match 'does not export' -and $r.note -match 'tell them here') $r }
Save-Picture 'guide-1'
Send-Key 0x11, 0x86; $r = Invoke-Tool sk_capture @{ action = 'list' };    Check 'wrong key does not count' ($r.guide.step -eq 1 -and -not $r.captures) $r
Save-Picture 'guide-wrong'
Send-Key 0x11, 0x87; $r = Invoke-Tool sk_capture @{ action = 'list' };    Check 'first of two' ($r.guide.step -eq 1 -and $r.captures[0].samples -eq 1) $r
Send-Key 0x11, 0x87; $r = Invoke-Tool sk_capture @{ action = 'list' };    Check 'next step' ($r.guide.step -eq 2 -and $r.guide.waiting_for -eq 'ctrl+F23') $r
Save-Picture 'guide-2'
Send-Key 0x11, 0x86; $r = Invoke-Tool sk_capture @{ action = 'list' };    Check 'guide finished' ($r.guide.finished -and $r.captures.Count -eq 2) $r
Save-Picture 'guide-done'
Send-Key 0x11, 0x86; $r = Invoke-Tool sk_capture @{ action = 'list' };    Check 'nothing after the end' (($r.captures | Where-Object { $_.label -eq 'game' }).samples -eq 1) $r
$r = Invoke-Tool sk_capture @{ action = 'guide'; steps = @(@{ text = 'x'; key = 'A'; label = 'x' }) };  Check 'guide refuses ordinary keys' $r.failed $r
$r = Invoke-Tool sk_capture @{ action = 'guide'; steps = @(@{ text = ''; key = 'F9'; label = 'x' }) };  Check 'guide needs text' $r.failed $r
$r = Invoke-Tool sk_capture @{ action = 'disarm' };                       Check 'guide ends' (-not $r.guide) $r
$r = Invoke-Tool sk_capture @{ action = 'clear' }

# Notifications
$r = Invoke-Tool sk_notify @{ text = '' };                                Check 'empty text refused' $r.failed $r
$r = Invoke-Tool sk_notify @{ text = 'x'; type = 'nope' };                Check 'unknown type refused' $r.failed $r
if ($canNotify) {
  Start-Sleep -Seconds 10
  $r = Invoke-Tool sk_notify @{ text = "100% %s %n ##id`n$([char]0xC4)$([char]0xE9)$([char]0x6F22)"; type = 'warning'; seconds = 20 }; Check 'text is only text' ($r.result -eq 'shown') $r
  Save-Picture 'text'
  $many = 1..25 | ForEach-Object { Invoke-Tool sk_notify @{ text = "n $_"; id = 'many'; seconds = 1 } }
  Check 'limited' (@($many | Where-Object { $_.error -match 'Too many' }).Count -gt 0)
  Start-Sleep -Seconds 11
}

# Watch
Set-State 1
$r = Invoke-Tool sk_watch @{ items = @("${state}:u32"); seconds = 30; triggers = @(@{ item = "${state}:u32"; equals = 33; text = 'The state is 33'; type = 'success' }) }
Check 'trigger' (-not $r.failed) $r
Set-State 32; Set-State 33; Start-Sleep -Milliseconds 600
Save-Picture 'trigger'
$r = Invoke-Tool sk_watch @{ action = 'read' };                           Check 'trigger fired once' ($r.notifications -eq 1) $r
if ($canNotify) { Check 'and was shown' ($r.last_notification -eq 'shown') $r } else { Check 'and says that it was not shown' ($r.last_notification -match 'not shown') $r }
Start-Sleep -Seconds 2; Set-State 34; Set-State 33; Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_watch @{ action = 'stop' };                           Check 'trigger fired again' ($r.notifications -eq 2) $r
$r = Invoke-Tool sk_watch @{ items = @($state); triggers = @(@{ item = 'other'; equals = 1; text = 'x' }) }; Check 'trigger of an unknown item' $r.failed $r
Set-State 1
$r = Invoke-Tool sk_watch @{ items = @("${state}:u32", "[exe+$($rva.pointer)]+4:u32"); seconds = 30; interval_ms = 5 }; Check 'watch' (-not $r.failed) $r
foreach ($s in 2, 3, 4) { Set-State $s }
$r = Invoke-Tool sk_watch @{ action = 'stop' }
$seen = @($r.events | ForEach-Object { $_.changed."${state}:u32" } | Where-Object { $null -ne $_ }) -join ','
Check 'watch saw each change' ($seen -eq '1,2,3,4') $r
Check 'watch counts' ($r.items[0].changes -eq 3 -and $r.items[1].changes -eq 0) $r.items
$r = Invoke-Tool sk_watch @{ action = 'read' };                           Check 'nothing watched any more' $r.failed $r

# Marks and summaries
Set-State 1
$r = Invoke-Tool sk_watch @{ items = @("${state}:u32", "exe+$($rva.real):f32"); seconds = 60; interval_ms = 5; keys = @{ 'F23' = 'pressed' } }; Check 'watch with keys' (-not $r.failed) $r
Set-State 10; Set-State 20
$r = Invoke-Tool sk_watch @{ action = 'mark'; label = 'second, "part"' };  Check 'mark' ($r.marked -eq 'second, "part"' -and $r.t -gt .5) $r
Set-State 30; Start-Sleep -Milliseconds 600
Send-Key 0x86
Set-State 40
$r = Invoke-Tool sk_watch @{ action = 'mark' };                            Check 'a mark needs a label' $r.failed $r
$r = Invoke-Tool sk_watch @{ action = 'read'; summary = $true }
Check 'summary by marks' (($r.parts.part -join '|') -eq 'start|second, "part"|pressed' -and $null -eq $r.events) $r
$p0, $p1, $p2 = $r.parts | ForEach-Object { $_.items[0] }
Check 'least, most, changes' ($p0.least -eq 1 -and $p0.most -eq 20 -and $p0.changes -eq 2 -and $p0.first -eq 1 -and $p0.last -eq 20) $p0
Check 'a part starts with the value before it' ($p1.first -eq 20 -and $p1.last -eq 30 -and $p1.changes -eq 1) $p1
Check 'average is by time' ($p1.average -gt 25 -and $p1.average -lt 30) $p1
Check 'seconds at each value' ($p1.seconds_at.'30' -gt .7 -and $p2.seconds_at.'40' -gt .1) $r
Check 'fastest change' ($p1.fastest_per_second -ge 95 -and $p1.fastest_per_second -le 105) $p1
Check 'constant value' ($r.parts[1].items[1].changes -eq 0 -and $r.parts[1].items[1].average -eq 1.5 -and $null -eq $r.parts[1].items[1].fastest_per_second) $r.parts[1].items[1]
$r = Invoke-Tool sk_watch @{ action = 'save' };                            Check 'save' (-not $r.failed -and (Test-Path -LiteralPath $r.file)) $r
$csv = @(Import-Csv -LiteralPath $r.file -Encoding UTF8)
Check 'csv' ($csv.Count -eq $r.rows -and ($csv.mark -contains 'second, "part"') -and $csv[-1]."${state}:u32" -eq '40') $csv
Remove-Item -LiteralPath $r.file
$r = Invoke-Tool sk_watch @{ action = 'stop'; summary = $true };           Check 'stop with a summary' ($r.parts.Count -eq 3 -and -not $r.running) $r
$r = Invoke-Tool sk_watch @{ items = @($state); keys = @{ 'A' = 'x' } };   Check 'watch refuses ordinary keys' $r.failed $r

# Stacks
$r = Invoke-Tool sk_stacks
Check 'stacks' (-not $r.failed -and $r.total_threads -gt 3 -and $r.stacks.Count -gt 1) $r
$main = @($r.stacks | Where-Object { $_.threads | Where-Object { $_.window } })
Check 'thread of the window' ($main.Count -eq 1 -and ($main[0].frames -join ' ') -match '\bexe\+') $main
Check 'stack goes down to the start' (($main[0].frames -join ' ') -match 'BaseThreadInitThunk|RtlUserThreadStart') $main
if ($hasPdb) { $r2 = Invoke-Tool sk_stacks @{ filter = 'dxgi.dll!'; depth = 40 }; Check 'names and lines of Special K' (($r2.stacks.frames -join ' ') -match 'dxgi\.dll!\S+.*\(\w+\.cpp:\d+\)') $r2; Check 'found the PDB' ($null -eq $r2.symbols) $r2 }
else         { Check 'says that there is no PDB' ($r.symbols -match 'PDB') $r }
[void][SkTest]::PostMessageW($hwnd, 0x8003, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_stacks @{ samples = 100; interval_ms = 10; threads = @('test busy') }
Check 'sampled a busy thread' ($r.threads.Count -eq 1 -and $r.threads[0].name -eq 'test busy' -and $r.threads[0].cpu_percent -gt 60 -and $r.threads[0].samples -ge 90) $r
Check 'functions' ($r.functions.Count -gt 1 -and $r.functions[0].total -gt 80) $r.functions
# Two threads with different stacks: what is listed per thread must add up, and the window's thread presents
$r = Invoke-Tool sk_stacks @{ samples = 40; interval_ms = 20; threads = @('test busy', "$($main[0].threads[0].thread)"); limit = 50 }
$consistent = $r.threads.Count -eq 2
foreach ($t in $r.threads) {
  $sum = ($t.stacks | Measure-Object percent -Sum).Sum
  if ([Math]::Abs($sum - 100) -gt $t.stacks.Count * .5 + 1) { $consistent = $false } # Each is rounded
  if ($t.window -and -not ($t.stacks | Where-Object { ($_.frames -join ' ') -match 'Present' })) { $consistent = $false }
}
Check 'stacks agree with their samples' $consistent $r
$r = Invoke-Tool sk_stacks @{ samples = 50; interval_ms = 10 };            Check 'busy threads are chosen' (@($r.threads | Where-Object { $_.name -eq 'test busy' }).Count -eq 1 -and @($r.threads | Where-Object { $_.window }).Count -eq 1) $r
$r = Invoke-Tool sk_stacks @{ samples = 2000; interval_ms = 1000 };        Check 'not for hours' $r.failed $r
$r = Invoke-Tool sk_stacks @{ threads = @('no such thread') };             Check 'unknown thread' $r.failed $r
$r = Invoke-Tool sk_frames @{ ms = 1000 };                                 Check 'game goes on' ($r.frames -gt 5) $r
[void][SkTest]::PostMessageW($hwnd, 0x8004, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 1200
$r = Invoke-Tool sk_stacks @{ filter = 'test lock' }
$locks = @($r.stacks.threads | Where-Object { $_.name -match 'test lock' })
if ($x64) {
  Check 'deadlock found' ($locks.Count -eq 2 -and -not @($locks | Where-Object { -not $_.deadlock })) $r
  Check 'and who waits for whom' (($locks[0].waits_for | ForEach-Object { $_.name }) -match 'test lock') $locks
}
else { Check 'waits in a lock' ($locks.Count -eq 2 -and ($r.stacks.frames -join ' ') -match 'RtlEnterCriticalSection') $r; Check 'says what is not known' ($r.warning -match 'deadlock') $r }
[void][SkTest]::PostMessageW($hwnd, 0x8002, [IntPtr]4000, [IntPtr]::Zero); Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_stacks
$main = @($r.stacks | Where-Object { $_.threads | Where-Object { $_.window } })
Check 'hung window thread' (($main[0].frames -join ' ') -match 'Sleep|Delay' -and ($main[0].frames -join ' ') -match 'exe\+') $main
Start-Sleep -Seconds 5

# Input
$r = Invoke-Tool sk_input @{ items = @("${state}:u32", "exe+$($rva.counter):u32"); seconds = .5 }
Check 'input' (-not $r.failed -and $r.samples -gt 10 -and $null -ne $r.keys_and_mouse -and $null -ne $r.special_k) $r
Check 'values of the game' ($r.game[0].value -eq 40 -and $r.game[0].changes -eq 0 -and $r.game[1].changes -gt 2) $r.game
Check 'window' ($null -ne $r.window -and $null -ne $r.cursor_in_client_area) $r
[void][SkTest]::PostMessageW($hwnd, 0x8006, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 600
$r = Invoke-Tool sk_input @{ seconds = .3 };                               Check 'says that a menu is open' (($r.notes -join ' ') -match 'menu') $r
[void][SkTest]::PostMessageW($hwnd, 0x1F, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 600
$r = Invoke-Tool sk_input @{ seconds = .3 };                               Check 'menu closed' (($r.notes -join ' ') -notmatch 'in a menu') $r

# Frame times
$r = Invoke-Tool sk_frames @{ ms = 2000; times = $true }
Check 'frame times' ($r.frames -gt 10 -and $r.seconds -ge 1.95 -and $r.seconds -lt 2.3 -and $r.ms.median -gt 0 -and $r.ms.most -ge $r.ms.p99 -and $r.ms.p99 -ge $r.ms.median -and $r.slowest.Count -ge 5 -and ($r.note -or $r.seen_together * 20 -le $r.frames)) $r
$r2 = Invoke-Tool sk_frames @{ ms = 1000 }
Check 'as many frames as counted' ([Math]::Abs($r.fps / $r2.fps - 1) -lt .25) @($r, $r2)
Write-Output "      $($r | ConvertTo-Json -Compress -Depth 4)"
[void][SkTest]::PostMessageW($hwnd, 0x8005, [IntPtr]::Zero, [IntPtr]::Zero)
$r = Invoke-Tool sk_frames @{ ms = 2000; times = $true };                  Check 'slow frame found' ($r.ms.most -gt 280 -and $r.ms.most -lt 450 -and $r.slowest[0].at_ms -gt 300 -and $r.slowest[0].at_ms -lt 1000) $r

# Code
$r = Invoke-Tool sk_code @{ action = 'refs'; at = $state }
Check 'refs' ($r.refs.Count -ge 2 -and -not @($r.refs | Where-Object { $_.code -notmatch "exe\+0x$($rva.state)\b" })) $r
$first = $r.refs[0].at
if ($x64) {
  $p = Invoke-Tool sk_code @{ action = 'refs'; at = "exe+$($rva.big)" }
  $one = $p.refs | Where-Object { $_.at -eq "exe+0x$($rva.rex)" }
  Check 'refs include prefixes' ($one -and $one.bytes -match '^48' -and $one.code -match 'rax') $p
}
$r = Invoke-Tool sk_code @{ action = 'disassemble'; at = $first; count = 5 };  Check 'disassemble' ($r.code.Count -eq 5 -and $r.code[0].at -eq $first) $r
$r = Invoke-Tool sk_code @{ action = 'disassemble'; at = 'exe'; count = 1 };   Check 'disassemble does not fail on data' ($r.code.Count -eq 1 -or $r.failed) $r
if ($x64) { $r = Invoke-Tool sk_code @{ action = 'disassemble'; at = "exe+$($rva.main)+40"; function = $true; count = 3 }; Check 'function start' ($r.function -eq "exe+0x$($rva.main)" -and $r.code[0].at -eq $r.function) $r }
$bytes = (Read-One "exe+$($rva.function):u8:16").values | ForEach-Object { $_.ToString('X2') }
$r = Invoke-Tool sk_code @{ action = 'find'; pattern = $bytes -join ' ' };     Check 'find' (@($r.hits) -contains "exe+0x$($rva.function)") $r
$bytes[3] = '??'
$r = Invoke-Tool sk_code @{ action = 'find'; pattern = $bytes -join ' ' };     Check 'find with a wildcard' (@($r.hits) -contains "exe+0x$($rva.function)") $r
$r = Invoke-Tool sk_code @{ action = 'find'; pattern = 'zz 11' };              Check 'bad pattern' $r.failed $r
$r = Invoke-Tool sk_code @{ action = 'find'; pattern = '?? ?? ??' };           Check 'empty pattern' $r.failed $r

# Signatures
$other = @{}
$otherDir = Join-Path $Work 'other'
Start-Process (Join-Path $otherDir 'other.exe') -ArgumentList '--addresses' -WorkingDirectory $otherDir -Wait
Get-Content (Join-Path $otherDir 'other.txt') | ForEach-Object { $n, $v = $_ -split '='; $other[$n] = $v }
Check 'the other build differs' ($other.state -ne $rva.state) "$($other.state) $($rva.state)"
$r = Invoke-Tool sk_signature @{ at = $state; files = @((Join-Path $Work $exe), (Join-Path $otherDir 'other.exe')) }
$good = @($r.signatures | Where-Object { $_.unique_everywhere })
Check 'signature in both builds' ($good.Count -ge 1) $r
if ($good.Count) {
  Check 'finds it in the same file'  ($good[0].leads_to."1 $exe" -eq "0x$($rva.state)") $good[0]
  Check 'finds it in another build'  ($good[0].leads_to.'2 other.exe' -eq "0x$($other.state)") $good[0]
  $r = Invoke-Tool sk_code @{ action = 'find'; pattern = $good[0].pattern }
  Check 'the pattern matches once'   (@($r.hits).Count -eq 1 -and $r.hits[0] -eq $good[0].matches_at) $r
}
$r = Invoke-Tool sk_signature @{ at = "exe+$($rva.function)"; files = @(Join-Path $otherDir 'other.exe') }; Check 'signature of code' ($r.signatures[0].leads_to.'1 other.exe' -eq "0x$($other.function)") $r
$r = Invoke-Tool sk_signature @{ at = $state; files = @($PSCommandPath) };  Check 'not a module' $r.failed $r
Check 'no temporary files left' (-not (Get-ChildItem $env:TEMP -Filter "sk-devtools-$($server.Id)-*"))
Stop-Server

# Writing
Start-Server full
$r = Invoke-Tool sk_attach @{ game = $exe; level = 'full' };              Check 'attach (full)' ($r.level -eq 'full') $r
Set-State 5
$r = Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '77' }, @{ at = "exe+$($rva.real)"; type = 'f32'; value = 9.5 }) }
Check 'write' (-not $r.failed -and $r.writes[0].before -eq 5 -and $r.writes[0].after -eq 77 -and $r.writes[1].after -eq 9.5) $r
Check 'written' ((Read-One "${state}:u32").value -eq 77)
$r = Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '78' }) }; Check 'write again' ($r.writes[0].after -eq 78) $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = "$state+1"; type = 'u16'; value = '1' }) }; Check 'overlap refused' ($r.failed -and $r.error -match 'overlaps') $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = "exe+$($rva.array)"; type = 'u16'; value = '1' }, @{ at = 'ffff0'; value = '1' }) }
Check 'all or nothing' ($r.failed -and (Read-One "exe+$($rva.array):u16").value -eq 10) $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = $state; type = 'u8'; value = '300' }) };  Check 'out of range' $r.failed $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = $state; type = 'f32'; value = 'abc' }) }; Check 'not a number' $r.failed $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '1'; typ = 'u8' }) };     Check 'misspelt key' $r.failed $r
$r = Invoke-Tool sk_snapshot;                                             Check 'listed as changes' ($r.memory_changes.Count -eq 2) $r.memory_changes
$r = Invoke-Tool sk_restore;                                              Check 'restore' (@($r.memory_restored | Where-Object { $_.result -eq 'restored' }).Count -eq 2) $r
Check 'restored' ((Read-One "${state}:u32").value -eq 5 -and (Read-One "exe+$($rva.real):f32").value -eq 1.5)

# Code, which is not writable
$before = (Read-One "exe+$($rva.unused):u8:4").values -join ','
$r = Invoke-Tool sk_write @{ writes = @(@{ at = "exe+$($rva.unused)"; type = 'bytes'; value = '90 90 90 90' }) }; Check 'write code' ($r.writes[0].after -eq '90909090') $r
Check 'code written' (((Read-One "exe+$($rva.unused):u8:4").values -join ',') -eq '144,144,144,144')
$r = Invoke-Tool sk_detach;                                               Check 'detach puts code back' ($r.memory_restored[0].result -eq 'restored') $r

# Changed by the game in between
$r = Invoke-Tool sk_attach @{ game = $exe; level = 'full' }
Check 'code is back' (((Read-One "exe+$($rva.unused):u8:4").values -join ',') -eq $before)
[void](Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '88' }) })
Set-State 6
$r = Invoke-Tool sk_detach;                                               Check 'skips what changed since' ($r.memory_restored[0].result -match 'skipped') $r

# Server gone
$r = Invoke-Tool sk_attach @{ game = $exe; level = 'full' }
[void](Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '99' }) })
$server.Kill(); $server.WaitForExit(); Start-Sleep -Seconds 1
Start-Server full
$r = Invoke-Tool sk_attach @{ game = $exe; level = 'full' }
Check 'undone after the server was killed' ((Read-One "${state}:u32").value -eq 6) (Read-One "${state}:u32")

# Keep
[void](Invoke-Tool sk_write @{ writes = @(@{ at = $state; value = '55' }) })
$r = Invoke-Tool sk_detach @{ keep_changes = $true };                     Check 'keep' ($r.memory_kept.Count -eq 1) $r
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })
Check 'kept' ((Read-One "${state}:u32").value -eq 55)

# The frame counter takes as long as asked
$r = Invoke-Tool sk_frames @{ ms = 2000 };                                Check 'frames takes its time' ($r.seconds -ge 1.95 -and $r.seconds -lt 2.5) $r

# The game closes
[void](Invoke-Tool sk_watch @{ items = @("${state}:u32"); seconds = 60 })
$app = Get-Process -Id $appId
[void][SkTest]::PostMessageW($hwnd, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
Check 'game exits' $app.WaitForExit(20000)
$r = Invoke-Tool sk_read @{ items = @($state) };                          Check 'reports the game closing' $r.failed $r
Stop-Server

if ($script:failures) { Write-Output "FAILED $($script:failures)"; exit 1 }
Write-Output 'All passed'
