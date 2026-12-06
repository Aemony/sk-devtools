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
  [DllImport("user32.dll")] public static extern IntPtr SendMessageTimeoutW(IntPtr h, uint m, IntPtr w, IntPtr l, uint flags, uint ms, out UIntPtr r);
  public static bool Answers(IntPtr h) { UIntPtr r; return SendMessageTimeoutW(h, 0, IntPtr.Zero, IntPtr.Zero, 0, 1000, out r) != IntPtr.Zero; }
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
$guiTid = [SkTest]::GetWindowThreadProcessId($hwnd, [ref] $appId)
$rva = @{}
Get-Content (Join-Path $Work 'skmcptest.txt') | ForEach-Object { $n, $v = $_ -split '='; $rva[$n] = $v }

function Start-Server([string] $level, [int] $hold = 0) {
  $i = New-Object Diagnostics.ProcessStartInfo (Join-Path $Bin 'sk-mcp.exe'), "--allow ${level}:$exe"
  $i.UseShellExecute = $false; $i.RedirectStandardInput = $true; $i.RedirectStandardOutput = $true; $i.CreateNoWindow = $true
  if ($hold) { $i.EnvironmentVariables['SK_DEVTOOLS_TEST_HOLD_MS'] = "$hold" } # Keeps each thread that it walks paused that long
  $i.StandardOutputEncoding = [Text.Encoding]::UTF8
  $script:server = [Diagnostics.Process]::Start($i)
  $script:id = 0
}

function Send-Request([string] $name, [hashtable] $arguments = @{}) { # Without waiting for the answer
  $script:id++
  $q = @{ jsonrpc = '2.0'; id = $script:id; method = 'tools/call'; params = @{ name = $name; arguments = $arguments } } | ConvertTo-Json -Depth 10 -Compress
  $b = [Text.Encoding]::UTF8.GetBytes($q + "`n")
  $script:server.StandardInput.BaseStream.Write($b, 0, $b.Length)
  $script:server.StandardInput.BaseStream.Flush()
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
  if ($r.content.Count -gt 1) { $v | Add-Member -NotePropertyName image -NotePropertyValue $r.content[1] -Force }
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
$r = Invoke-Tool sk_modules;                                              Check 'observe cannot read the loader' $r.failed $r
$r = Invoke-Tool sk_timeline;                                             Check 'observe cannot read the timeline' $r.failed $r
$r = Invoke-Tool sk_hooks;                                                Check 'observe cannot look for hooks' $r.failed $r
$r = Invoke-Tool sk_dump;                                                 Check 'observe cannot write dumps' $r.failed $r
$r = Invoke-Tool sk_trace;                                                Check 'observe cannot trace' ($r.failed -and $r.error -match 'full') $r

# Screenshot: the app clears to 0.1, 0.2, 0.4
$r = Invoke-Tool sk_screenshot @{ max_width = 400 }
Check 'screenshot' (-not $r.failed -and $r.width -ge 700 -and $r.height -ge 500 -and $r.picture.width -eq 400 -and $r.image.mimeType -eq 'image/png') $r
if ($r.image) {
  Add-Type -AssemblyName System.Drawing
  $bmp = [Drawing.Bitmap]::new([IO.MemoryStream]::new([Convert]::FromBase64String($r.image.data)))
  $px = $bmp.GetPixel([int]($bmp.Width / 2), [int]($bmp.Height * 3 / 4)); $bmp.Dispose()
  if ($r.warning) { Write-Output "      not checked, covered: $($r.warning)" }
  else {
    $same = [Math]::Abs($px.R - 26) -le 8 -and [Math]::Abs($px.G - 51) -le 8 -and [Math]::Abs($px.B - 102) -le 8
    Check 'the colour the app clears to' $same "$px"
    if (-not $same) { [IO.File]::WriteAllBytes((Join-Path $Work 'screenshot.png'), [Convert]::FromBase64String($r.image.data)) }
  }
  if ($r.display.capture_format -match 'FLOAT') { Check 'light in nits' ($r.light.max_nits -gt 0 -and $r.light.average_nits -gt 0 -and $null -ne $r.display.sdr_white_nits) $r.light }
  Write-Output "      $($r.display | ConvertTo-Json -Compress) $($r.light | ConvertTo-Json -Compress)"
}
$r = Invoke-Tool sk_screenshot @{ area = 'window'; save = $true; brightness = 'peak' }
Check 'saved at full size' (-not $r.failed -and ($r.files.Count -ge 1) -and -not @($r.files | Where-Object { -not (Test-Path -LiteralPath $_) })) $r
foreach ($f in $r.files) { Remove-Item -LiteralPath $f }
$r = Invoke-Tool sk_screenshot @{ area = 'desktop' };                     Check 'unknown area' $r.failed $r
$r = Invoke-Tool sk_watch @{ items = @($state) };                         Check 'observe cannot watch memory' $r.failed $r

# Config: only files, so observe is enough. SK reads them only at start, so these two change nothing in the game
$custom = Join-Path $Work 'custom_dxgi.ini'; $otherIni = Join-Path $Work 'other.ini'
Set-Content -LiteralPath $custom -Value "[Render.FrameRate]`r`nTargetFPS=77" -Encoding utf8
Set-Content -LiteralPath $otherIni -Value "[Render.FrameRate]`r`nTargetFPS=12`r`n[Fake.Section]`r`nX=1" -Encoding unicode
$r = Invoke-Tool sk_config
$game = @($r.files | Where-Object { $_.role -eq 'game' })
Check 'config files' ($game.Count -eq 1 -and $game[0].exists -and $game[0].keys -gt 20 -and $game[0].path -match 'dxgi\.ini$' -and $r.files.Count -eq 8) $r.files
Check 'what custom overrides' (@($r.overridden | Where-Object { $_.key -eq 'TargetFPS' -and $_.from -eq 'custom' -and $_.in_effect -eq '77' }).Count -eq 1) $r.overridden
$r = Invoke-Tool sk_config @{ filter = 'FrameRate/TargetFPS' }
Check 'a key in each file' ($r.values.Count -eq 1 -and $null -ne $r.values[0].game -and $r.values[0].custom -eq '77' -and $r.values[0].from -eq 'custom') $r
$r = Invoke-Tool sk_config @{ compare = $otherIni }
Check 'compare with another INI' (@($r.compare.different | Where-Object { $_.key -eq 'TargetFPS' -and $_.other -eq '12' -and $_.game -eq '77' }).Count -eq 1 -and ($r.compare.only_in_other -contains 'Fake.Section/X=1')) $r.compare
$r = Invoke-Tool sk_config @{ compare = $PSCommandPath };                 Check 'compares only INIs' $r.failed $r
Remove-Item -LiteralPath $custom, $otherIni

# Console variables need only observe too
$r = Invoke-Tool sk_watch @{ variables = @('TargetFPS'); seconds = 10 };  Check 'watch a console variable' (-not $r.failed -and $r.variables -eq 1) $r
Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_watch @{ action = 'stop' }
Check 'its value' ($r.variable_samples -gt 3 -and $r.items[0].item -eq 'TargetFPS' -and $r.items[0].now -is [ValueType] -and $null -eq $r.variables_stopped) $r
$r = Invoke-Tool sk_watch @{ variables = @('NoSuchVariable') };           Check 'unknown variable' $r.failed $r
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
$r = Invoke-Tool sk_stacks @{ depth = 40 }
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

# Code made while running (JIT), outside every module: with Windows' unwind data in 64-bit, as Mono registers it
[void][SkTest]::PostMessageW($hwnd, 0x800C, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_stacks @{ threads = @('test jit'); depth = 40 }
$jit = ($r.stacks[0].frames -join ' | ')
if ($x64) { Check 'walks through JIT code' ($jit -match '0x[0-9a-f]+ \(in 0x[0-9a-f]+\)' -and $jit -match 'BaseThreadInitThunk|RtlUserThreadStart' -and $r.code_outside_modules.functions -ge 1 -and -not $r.code_outside_modules.mono) $r }
else      { Check 'JIT code without unwind data' ($jit -match '\(no module\)' -and $null -ne $r.code_outside_modules) $r }
Check 'stacks are guarded' ($null -eq $r.unguarded) $r

# Stutter: only what the window's thread did in slow frames, and what is in them more than in others
[void][SkTest]::PostMessageW($hwnd, 0x800D, [IntPtr]60, [IntPtr]::Zero)
$r = Invoke-Tool sk_stacks @{ slow_ms = 25; seconds = 3; threads = @("$guiTid"); depth = 40 }
Check 'slow frames found' (-not $r.failed -and $r.frames.slow -ge 10 -and $r.samples_in_slow_frames -gt 20 -and $r.samples_in_other_frames -gt 20) $r
$culprit = @($r.functions | Where-Object { $_.slow_percent -ge 70 -and $_.other_percent -le 20 -and $_.function -match '^exe\+' })
Check 'what is only in slow frames' ($culprit.Count -ge 1) $r.functions
Check 'stacks of slow frames' (($r.threads[0].stacks[0].frames -join ' ') -match 'Sleep|Delay|ReadFile|exe\+') $r.threads
Start-Sleep -Seconds 1
$r = Invoke-Tool sk_stacks @{ seconds = 2 };                               Check 'seconds only with slow_ms' $r.failed $r
$r = Invoke-Tool sk_stacks @{ slow_ms = 25; samples = 5 };                Check 'slow_ms without samples' $r.failed $r

# Symbols of every module, from the symbol path
$r = Invoke-Tool sk_stacks @{ symbols = 'server'; depth = 40 }
if ($r.symbols.warning) { Check 'says that it cannot download' ($r.symbols.warning -match 'symsrv') $r.symbols }
else {
  Check 'symbols of Windows' (($r.symbols.with_pdb -join ' ') -match 'ntdll') $r.symbols
  $nt = @($r.stacks.frames | Where-Object { $_ -match '^ntdll\.dll' })
  Check 'named from the PDB' ($nt.Count -gt 0 -and -not ($nt | Where-Object { $_ -notmatch '^ntdll\.dll!\w' })) $nt
}
$r = Invoke-Tool sk_stacks @{ symbols = 'elsewhere' };                    Check 'unknown symbols' $r.failed $r

# Dumps
$r = Invoke-Tool sk_dump @{ comment = 'memory.ps1' }
Check 'dump' (-not $r.failed -and (Test-Path -LiteralPath $r.file) -and $r.mb -gt 0 -and $r.warning) $r
Check 'dump of a snapshot' ($null -eq $r.paused) $r
if (-not $x64) {
  Check 'dump has the 32-bit stacks' ($r.stacks_32bit -ge $main[0].threads.Count -and (Test-Path -LiteralPath $r.x86_script)) $r
  if ((Get-Command cdb -ErrorAction SilentlyContinue) -and $r.x86_script) {
    $cf = Join-Path $Work 'x86-q.txt'
    [IO.File]::WriteAllText($cf, [IO.File]::ReadAllText($r.x86_script) + "q`n")
    $k = (cdb -z $r.file -cf $cf 2>&1 | Out-String)
    Check 'cdb walks the 32-bit stacks' ($k -match "(?i)$([regex]::Escape([IO.Path]::GetFileNameWithoutExtension($exe)))(!|\+0x)") ($k.Substring([Math]::Max(0, $k.Length - 3000)))
  }
  Remove-Item -LiteralPath $r.x86_script -ErrorAction SilentlyContinue
}
$small = 0
if (-not $r.failed) {
  $f = [IO.File]::OpenRead($r.file); $b = New-Object byte[] 4; [void]$f.Read($b, 0, 4); $f.Close()
  Check 'a minidump' ([Text.Encoding]::ASCII.GetString($b) -eq 'MDMP')
  $small = (Get-Item -LiteralPath $r.file).Length; Remove-Item -LiteralPath $r.file
}
$r = Invoke-Tool sk_dump @{ threads = @("$($main[0].threads[0].thread)") }; Check 'dump of one thread' ($r.threads.Count -eq 1 -and (Get-Item -LiteralPath $r.file).Length -lt $small) $r
if (-not $r.failed) { Remove-Item -LiteralPath $r.file }
$r = Invoke-Tool sk_dump @{ kind = 'full' };                              Check 'full dump' (-not $r.failed -and (Get-Item -LiteralPath $r.file).Length -gt $small * 2) $r
if (-not $r.failed) { Remove-Item -LiteralPath $r.file }
$r = Invoke-Tool sk_dump @{ kind = 'everything' };                        Check 'unknown kind of dump' $r.failed $r
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after dumps' ($r.frames -gt 2) $r

# A dump when the game hangs, once per hang
$r = Invoke-Tool sk_watch @{ hang = @{ seconds = 2 }; seconds = 30 };    Check 'watch for hangs' (-not $r.failed -and $r.hang.seconds -eq 2) $r
$r = Invoke-Tool sk_watch @{ hang = @{ minutes = 2 } };                    Check 'unknown hang key' $r.failed $r
$r = Invoke-Tool sk_watch @{ hang = @{ seconds = 2 }; seconds = 30 }
Start-Sleep -Seconds 2
$r = Invoke-Tool sk_watch @{ action = 'read' };                            Check 'no hang while the game runs' ($r.hangs.Count -eq 0 -and -not $r.hang_note) $r
[void][SkTest]::PostMessageW($hwnd, 0x8002, [IntPtr]5000, [IntPtr]::Zero)
Start-Sleep -Seconds 8
$r = Invoke-Tool sk_watch @{ action = 'stop' }
$h = @($r.hangs)
Check 'dump when hung' ($h.Count -eq 1 -and $h[0].dump -and (Test-Path -LiteralPath $h[0].dump) -and $h[0].why -and $r.hang_warning) $r
foreach ($x in $h) {
  if ($x.dump -and (Test-Path -LiteralPath $x.dump)) { Remove-Item -LiteralPath $x.dump }
  if ($x.x86_script) { Remove-Item -LiteralPath $x.x86_script -ErrorAction SilentlyContinue }
}

# Modules
$r = Invoke-Tool sk_modules
Check 'modules' (-not $r.failed -and $r.total -gt 10 -and $r.modules[0].name -eq $exe -and $r.modules[0].n -eq 1) $r
$sk = @($r.modules | Where-Object { $_.kind -eq 'Special K' })
Check 'Special K among them' ($sk.Count -eq 1 -and $sk[0].name -eq 'dxgi.dll' -and $sk[0].path) $sk
$d3d = @($r.modules | Where-Object { $_.name -eq 'd3d11.dll' })
Check 'when and why' ($d3d.Count -eq 1 -and $d3d[0].ms -gt 0 -and $d3d[0].reason) $d3d
Check 'no loader lock held' ($null -eq $r.loader_lock -and $null -eq $r.not_ready) $r
$before = ($r.modules | Measure-Object ms -Maximum).Maximum
[void][SkTest]::PostMessageW($hwnd, 0x8008, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_modules @{ filter = 'msimg32' }
Check 'a dynamic load' ($r.modules.Count -eq 1 -and $r.modules[0].reason -eq 'dynamic' -and $r.modules[0].ms -ge $before -and $r.modules[0].n -eq $r.total) $r
$r = Invoke-Tool sk_modules @{ windows = $false };                        Check 'without Windows' (-not ($r.modules | Where-Object { $_.name -eq 'kernel32.dll' }) -and ($r.modules | Where-Object { $_.name -eq $exe })) $r
[void][SkTest]::PostMessageW($hwnd, 0x8009, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 500
$r = Invoke-Tool sk_modules @{ limit = 1 };                               Check 'who holds the loader lock' ($r.loader_lock.name -eq 'test loader lock' -and $r.not_shown -gt 0) $r

# Timeline
$r = Invoke-Tool sk_timeline @{ limit = 5000 }
Check 'timeline' (-not $r.failed -and $r.events.Count -gt 20) $r
Check 'timeline knows the loader lock too' ($r.now.loader_lock.name -eq 'test loader lock') $r.now
$ordered = $true; for ($i = 1; $i -lt $r.events.Count; $i++) { if ($r.events[$i].ms -lt $r.events[$i - 1].ms) { $ordered = $false } }
Check 'in order of time' $ordered
$lock = @($r.events | Where-Object { $_.kind -eq 'thread' -and $_.text -match 'test lock 0' })
Check 'threads, and where they start' ($lock.Count -eq 1 -and $lock[0].text -match 'starts in exe\+') $lock
$logs = @($r.events | Where-Object { $_.kind -eq 'log' })
Check "Special K's log on the same clock" ($logs.Count -gt 5 -and $logs[0].ms -ge -5000 -and $logs[-1].ms -le $r.now.ms) ($r.notes)
Check 'modules on the same clock' (@($r.events | Where-Object { $_.kind -eq 'module' -and $_.text -match '^msimg32.dll \(dynamic' }).Count -eq 1)
Check 'gaps' ($r.longest_gaps.Count -ge 1 -and $r.longest_gaps[0].ms -ge 100) $r.longest_gaps
$r = Invoke-Tool sk_timeline @{ kinds = @('thread'); filter = 'test lock' }; Check 'kinds and filter' ($r.events.Count -eq 2 -and -not ($r.events | Where-Object { $_.kind -ne 'thread' })) $r
$r = Invoke-Tool sk_timeline @{ from_ms = 1e9 };                          Check 'nothing after the end' ($r.events.Count -eq 0) $r
$r = Invoke-Tool sk_timeline @{ kinds = @('nope') };                      Check 'unknown kind' $r.failed $r
Start-Sleep -Seconds 3
$r = Invoke-Tool sk_timeline @{ limit = 1 };                              Check 'loader lock released' ($null -eq $r.now.loader_lock -and $r.more_from_ms) $r.now

# Hooks
$r = Invoke-Tool sk_hooks
Check 'hooks' (-not $r.failed -and $r.checked.Count -ge 5 -and -not ($r.checked | Where-Object { $_.error })) $r.checked
$mine = @($r.hooks | Where-Object { $_.owner_kind -eq 'Special K' })
Check "Special K's hooks" ($mine.Count -ge 1 -and $mine[0].owner -eq 'dxgi.dll') $r.by_owner
Check 'nothing but jumps' (-not ($r.hooks | Where-Object { $_.kind -ne 'jump' })) ($r.hooks | Where-Object { $_.kind -ne 'jump' })
Check 'not yet hooked by the game' (-not ($r.hooks + $r.import_hooks | Where-Object { $_.owner_kind -eq 'the game' })) $r
[void][SkTest]::PostMessageW($hwnd, 0x8007, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 400
$r = Invoke-Tool sk_hooks @{ owner = 'the game' }
$beep = @($r.hooks | Where-Object { $_.at -match 'MessageBeep' })
Check 'a hook of the game, through a relay' ($beep.Count -eq 1 -and $beep[0].owner -eq $exe -and $beep[0].to.Count -eq 2 -and $beep[0].to[1] -match '^exe\+') $r
$iat = @($r.import_hooks | Where-Object { $_.imports -match 'GetKeyboardType' })
Check 'a hook in the import table' ($iat.Count -eq 1 -and $iat[0].in -eq $exe -and $iat[0].points_to -match '^exe\+') $r.import_hooks
Check 'owner filter' (-not ($r.hooks + $r.import_hooks | Where-Object { $_.owner_kind -ne 'the game' })) $r
$r = Invoke-Tool sk_hooks @{ modules = @('user32.dll'); imports = $false }; Check 'chosen modules' ($r.checked.Count -eq 1 -and $r.import_hooks.Count -eq 0 -and ($r.hooks | Where-Object { $_.at -match 'MessageBeep' })) $r
$r = Invoke-Tool sk_hooks @{ modules = @('nothere.dll') };                Check 'unknown module' $r.failed $r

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

# A console variable that changes, with memory at the same time
$r = Invoke-Tool sk_watch @{ items = @("${state}:u32"); variables = @('TargetFPS'); seconds = 20; triggers = @(@{ item = 'TargetFPS'; equals = 33; text = 'The limit is 33' }) }
Check 'watch memory and a variable' (-not $r.failed -and $r.watching -eq 1 -and $r.variables -eq 1) $r
Start-Sleep -Milliseconds 300
$r = Invoke-Tool sk_set @{ name = 'TargetFPS'; value = '33' };            Check 'set the limit' (-not $r.failed) $r
Set-State 7; Start-Sleep -Milliseconds 300
$r = Invoke-Tool sk_watch @{ action = 'stop'; summary = $true }
$v = @($r.items | Where-Object { $_.item -eq 'TargetFPS' })
Check 'variable change seen' ($v.Count -eq 1 -and $v[0].changes -eq 1 -and $v[0].now -eq 33 -and $r.notifications -eq 1 -and $r.items[0].now -eq 7) $r
$r = Invoke-Tool sk_restore;                                              Check 'limit put back' (-not $r.failed) $r

# Trace of the swap chain
$r = Invoke-Tool sk_trace @{ seconds = 30 }
Check 'trace' (-not $r.failed -and ($r.patched -contains 'Present') -and ($r.patched -contains 'ResizeBuffers') -and ($r.patched -contains 'SetColorSpace1')) $r
Start-Sleep -Milliseconds 500
[void][SkTest]::PostMessageW($hwnd, 0x800A, [IntPtr]640, [IntPtr]480); Start-Sleep -Milliseconds 300
[void][SkTest]::PostMessageW($hwnd, 0x800B, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 300
$r = Invoke-Tool sk_trace @{ action = 'read' }
$rb = @($r.events | Where-Object { $_.call -eq 'ResizeBuffers' -and $_.args.width -eq 640 -and $_.args.height -eq 480 })
Check 'ResizeBuffers with its arguments' ($rb.Count -ge 1 -and $rb[0].result -eq 'S_OK' -and $rb[0].caller -and $rb[0].thread) $r
$cs = @($r.events | Where-Object { $_.call -eq 'SetColorSpace1' -and $_.args.color_space -match 'sRGB' })
Check 'SetColorSpace1' ($cs.Count -ge 1) $r.events
$ml = @($r.events | Where-Object { $_.call -eq 'SetMaximumFrameLatency' })
Check 'a call that fails' ($ml.Count -ge 1 -and $ml[0].result -ne 'S_OK') $ml
$p = @($r.counts | Where-Object { $_.call -match '^Present sync=0 ' }) # Special K may add flags, e.g. ALLOW_TEARING
Check 'Present counted by flags' ($p.Count -eq 1 -and $p[0].count -gt 10 -and $p[0].results.S_OK -gt 0) $r.counts
Write-Output "      callers: $(@($r.events | ForEach-Object { "$($_.call) <- $($_.caller)" }) -join '; ')"
$r = Invoke-Tool sk_trace @{ action = 'stop' };                           Check 'trace stopped' (-not $r.failed -and $r.patched.Count -eq 0 -and $null -eq $r.left_in_place) $r
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after the trace' ($r.frames -gt 2) $r
[void][SkTest]::PostMessageW($hwnd, 0x800A, [IntPtr]800, [IntPtr]600)
[void](Invoke-Tool sk_trace @{ seconds = 5 })
[void](Invoke-Tool sk_detach)
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })
$r = Invoke-Tool sk_trace @{ action = 'read' };                           Check 'detach ends the trace' (-not $r.failed -and $r.patched.Count -eq 0 -and -not $r.recording) $r

# Files the game reads, and in which frames
$r = Invoke-Tool sk_files @{ seconds = 30 }
Check 'file trace' (-not $r.failed -and $r.recording -and $null -eq $r.not_hooked) $r
[void][SkTest]::PostMessageW($hwnd, 0x800D, [IntPtr]5, [IntPtr]::Zero); Start-Sleep -Seconds 2
$r = Invoke-Tool sk_files @{ action = 'read'; slow_ms = 25 }
$dat = @($r.files | Where-Object { $_.file -match 'skmcptest\.dat$' })
Check 'file read' ($dat.Count -eq 1 -and $dat[0].opens -ge 5 -and $dat[0].reads -ge 5 * 16 -and $dat[0].bytes -ge 5MB) $r.files
$sf = @($r.slow_frames | Where-Object { ($_.files.file -join ' ') -match 'skmcptest\.dat' })
Check 'read in slow frames' ($sf.Count -ge 3 -and $sf[0].reads -ge 16) $r.slow_frames
$c = @($r.slowest | Where-Object { $_.file -match 'skmcptest\.dat' })
Check 'who read it' ($c.Count -ge 1 -and $c[0].caller -match 'exe\+' -and $c[0].thread -eq $guiTid) $c
$r = Invoke-Tool sk_files @{ action = 'stop' };                           Check 'file trace stopped' (-not $r.failed -and -not $r.recording) $r
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after the file trace' ($r.frames -gt 2) $r
[void](Invoke-Tool sk_files @{ seconds = 30 })
[void](Invoke-Tool sk_detach)
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })
$r = Invoke-Tool sk_files @{ action = 'read' };                           Check 'detach ends the file trace' (-not $r.failed -and -not $r.recording) $r
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after that' ($r.frames -gt 2) $r

# A stub with sk_patch: read_big loads g_big; in 64-bit code RIP-relative, so {orig} must be moved right
$big = "exe+$($rva.rex)"
$siteBefore = (Read-One "${big}:u8:8").values -join ','
$patch = @{ at = $big; code = $(if ($x64) { "{orig}`nmov qword ptr [exe+$($rva.patched)],rax" } else { "mov dword ptr [exe+$($rva.patched)],12345678h`n{orig}" }) }
if (-not $x64) {
  $r = Invoke-Tool sk_patch $patch;                                       Check 'patch needs from in 32-bit code' ($r.failed -and $r.error -match 'from') $r
}
$patch.from = $big # read_big is a leaf function: no unwind data in 64-bit code either
$r = Invoke-Tool sk_patch @{ at = "$big+1"; code = '{orig}'; from = $big }; Check 'patch refuses the middle of an instruction' ($r.failed -and $r.error -match 'not the start') $r
$r = Invoke-Tool sk_patch @{ at = $big; code = '{orig}'; from = $big; length = 6 }; Check 'patch refuses a length inside an instruction' ($r.failed -and $r.error -match 'ends inside') $r
$r = Invoke-Tool sk_patch @{ at = $big; code = 'mov eax,[nothing]'; from = $big }; Check 'patch refuses code it cannot assemble' ($r.failed -and $r.error -match 'assemble') $r
Check 'nothing patched yet' (((Read-One "${big}:u8:8").values -join ',') -eq $siteBefore)
$r = Invoke-Tool sk_patch $patch
Check 'patch' (-not $r.failed -and $r.stub -and $r.length -ge 5 -and $r.jump -match '^e9' -and $r.replaced.Count -ge 1) $r
Start-Sleep -Milliseconds 300
$want = if ($x64) { 0x1122334455667788 } else { 0x12345678 }
$v = (Read-One "exe+$($rva.patched):$(if ($x64) { 'u64' } else { 'u32' })").value
Check 'the stub runs, with the moved instruction' ($v -eq $want) $v
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on with the patch' ($r.frames -gt 2) $r
$r = Invoke-Tool sk_patch $patch;                                         Check 'the same site twice is refused' ($r.failed -and $r.error -match 'overlaps') $r
$r = Invoke-Tool sk_snapshot;                                             Check 'patch listed as a change' (@($r.memory_changes | Where-Object { $_.stub }).Count -eq 1) $r.memory_changes
$r = Invoke-Tool sk_restore;                                              Check 'restore takes the patch out' (@($r.memory_restored | Where-Object { $_.result -eq 'restored' }).Count -eq 1) $r
Check 'site is back' (((Read-One "${big}:u8:8").values -join ',') -eq $siteBefore)
[void](Invoke-Tool sk_write @{ writes = @(@{ at = "exe+$($rva.patched)"; value = '0' }) }); Start-Sleep -Milliseconds 300
Check 'the stub runs no more' ((Read-One "exe+$($rva.patched):u32").value -eq 0)
[void](Invoke-Tool sk_restore)
$r = Invoke-Tool sk_patch $patch;                                         Check 'patch again' (-not $r.failed) $r
$r = Invoke-Tool sk_detach;                                               Check 'detach takes the patch out' (@($r.memory_restored | Where-Object { $_.result -eq 'restored' }).Count -eq 1) $r
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })
Check 'site is back after detach' (((Read-One "${big}:u8:8").values -join ',') -eq $siteBefore)
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after the patch' ($r.frames -gt 2) $r

# Assembly
$r = Invoke-Tool sk_code @{ action = 'assemble'; at = "exe+$($rva.unused)"; code = "mov eax,dword ptr [exe+$($rva.state)]`nret" }
Check 'assemble, checked by the debugger engine' (-not $r.failed -and $r.check.Count -eq 2 -and $r.check[0].code -match "exe\+0x$($rva.state)" -and $r.check[1].code -eq 'ret') $r
$r = Invoke-Tool sk_write @{ writes = @(@{ at = "exe+$($rva.unused)"; type = 'asm'; value = 'xor eax,eax; ret' }) }
Check 'write assembly' (-not $r.failed -and $r.writes[0].after -eq '31c0c3') $r
[void](Invoke-Tool sk_restore)

# Hardware breakpoints
$counter = "exe+$($rva.counter)"
$r = Invoke-Tool sk_breakpoint @{ at = $counter; seconds = 2 }
$w = @($r.instructions | Where-Object { $_.code -match "exe\+0x$($rva.counter)" })
Check 'breakpoint on writes' (-not $r.failed -and $r.hits -gt 10 -and $w.Count -ge 1 -and $w[0].stacks.Count -ge 1 -and $w[0].thread -eq $guiTid -and
                               $null -ne $w[0].value_after -and $r.still_set -eq 0 -and $r.state -match 'time') $r
if ($w.Count) { Write-Output "      writer: $($w[0].at) $($w[0].code) <- $(@($w[0].stacks)[0].callers -join ' <- ')" }
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after the breakpoint' ($r.frames -gt 2) $r
$r = Invoke-Tool sk_breakpoint @{ at = "exe+$($rva.function)"; kind = 'execute'; seconds = 1 }
Check 'breakpoint on execution' (-not $r.failed -and $r.hits -gt 5 -and $r.instructions[0].at -eq "exe+0x$($rva.function)" -and
                                 $r.instructions[0].stacks[0].callers[0] -match '^exe\+') $r
$r = Invoke-Tool sk_breakpoint @{ at = $state; seconds = 15; wait = $false; when = @{ equals = 9 } }
Check 'breakpoint waits' (-not $r.failed -and $r.state -eq 'waiting') $r
Set-State 4
$r = Invoke-Tool sk_breakpoint @{ action = 'read' };                      Check 'not armed before the value' ($r.state -eq 'waiting' -and $r.hits -eq 0) $r
Set-State 9; Set-State 3
$r = Invoke-Tool sk_breakpoint @{ action = 'stop' }
Check 'armed by the value' ($r.hits -eq 1 -and $r.instructions[0].value_after -eq 3 -and $r.state -match 'stopped' -and $r.still_set -eq 0) $r
$r = Invoke-Tool sk_breakpoint @{ at = $counter; seconds = 1; when = @{ changes_by = 0x7FFFFFFF } }
Check 'condition never met' (-not $r.failed -and $r.hits -eq 0 -and $r.state -match 'before the condition') $r
$r = Invoke-Tool sk_breakpoint @{ at = "$state+1" };                      Check 'breakpoint refuses a misaligned address' ($r.failed) $r
$r = Invoke-Tool sk_breakpoint @{ at = $state; seconds = 300 };           Check 'breakpoint refuses more than 240 s' ($r.failed) $r
$r = Invoke-Tool sk_breakpoint @{ at = $counter; seconds = 60; wait = $false }; Check 'breakpoint in the background' (-not $r.failed) $r
Start-Sleep -Milliseconds 500
[void](Invoke-Tool sk_detach)
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })
$r = Invoke-Tool sk_breakpoint @{ action = 'read' }
Check 'detach ends the breakpoint' (-not $r.failed -and $r.state -match 'stopped' -and $r.still_set -eq 0) $r
$r = Invoke-Tool sk_frames @{ ms = 500 };                                 Check 'game goes on after that' ($r.frames -gt 2) $r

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

# A thread that sk-mcp paused when it was killed: the bridge resumes it
Stop-Server
Start-Server full 6000
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })
Send-Request sk_stacks @{ threads = @("$guiTid") }
Start-Sleep -Milliseconds 1500
Check 'the walk holds the window' (-not [SkTest]::Answers($hwnd))
$server.Kill(); $server.WaitForExit()
Start-Sleep -Milliseconds 700
Check 'resumed after sk-mcp was killed' ([SkTest]::Answers($hwnd))
Start-Server full
[void](Invoke-Tool sk_attach @{ game = $exe; level = 'full' })

# The game closes
[void](Invoke-Tool sk_watch @{ items = @("${state}:u32"); seconds = 60 })
$app = Get-Process -Id $appId
[void][SkTest]::PostMessageW($hwnd, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
Check 'game exits' $app.WaitForExit(20000)
$r = Invoke-Tool sk_read @{ items = @($state) };                          Check 'reports the game closing' $r.failed $r
Stop-Server

if ($script:failures) { Write-Output "FAILED $($script:failures)"; exit 1 }
Write-Output 'All passed'
