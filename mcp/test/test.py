"""Tests sk-mcp and the bridge with a small D3D11 app and a local copy of Special K.

  python test.py <SpecialK64.dll or SpecialK32.dll> <empty work folder>

Opens a window. Changes only settings in the game's own INI, and checks that SK's global INIs stay as they are
(when --global is given the folder that holds them), apart from widget positions, which Special K itself saves to
the global osd.ini to fit the window: back that file up first. Needs build.cmd to have been run.
"""
import hashlib, json, os, shutil, struct, subprocess, sys, threading, time, queue, ctypes
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MCP  = ROOT / 'bin' / 'sk-mcp.exe'
dll, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
GLOBAL = Path(sys.argv[sys.argv.index('--global') + 1]) if '--global' in sys.argv else None
failures = 0


def check(what, ok, detail=''):
    global failures
    failures += not ok
    print(('ok    ' if ok else 'FAIL  ') + what + ('' if ok else f'  {detail}'), flush=True)


class Server:
    def __init__(self, *args):
        self.p = subprocess.Popen([MCP, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.q, self.id = queue.Queue(), 0
        threading.Thread(target=self.reader, daemon=True).start()

    def reader(self):
        for line in self.p.stdout:
            self.q.put(line)

    def raw(self, line):
        self.p.stdin.write(line.encode() + b'\n')
        self.p.stdin.flush()

    def ask(self, method, timeout=40, **params):
        self.id += 1
        self.raw(json.dumps({'jsonrpc': '2.0', 'id': self.id, 'method': method, 'params': params}))
        r = json.loads(self.q.get(timeout=timeout))
        assert r['id'] == self.id, r
        return r

    def tool(self, tool, **args):
        r = self.ask('tools/call', name=tool, arguments=args)['result']
        return not r['isError'], json.loads(r['content'][0]['text'])

    def close(self):
        self.p.stdin.close()
        return self.p.wait(10)


def machine(path):
    d = path.read_bytes()
    return struct.unpack_from('<H', d, struct.unpack_from('<I', d, 60)[0] + 4)[0]


def hashes():
    """Without the widget layout, which Special K itself adjusts to the size of the window, in any game"""
    if not GLOBAL: return {}
    skip = (b'Position=', b'MaxSize=', b'MinSize=', b'Size=')
    return {f.name: hashlib.sha256(b''.join(l for l in f.read_bytes().replace(b'\0', b'').splitlines()
                                            if not l.startswith(skip))).hexdigest() for f in GLOBAL.glob('*.ini')}


def journal(): return work / 'sk-bridge.journal.json'


class Game:
    """Special K can restart the process on its first run, so this follows the window."""
    def __init__(self):
        subprocess.Popen([work / EXE], cwd=work)
        time.sleep(10)
        self.hwnd = ctypes.windll.user32.FindWindowW('skmcptest', None)
        pid = ctypes.c_ulong()
        ctypes.windll.user32.GetWindowThreadProcessId(ctypes.c_void_p(self.hwnd), ctypes.byref(pid))
        self.pid = pid.value
        self.handle = ctypes.windll.kernel32.OpenProcess(0x101000, False, self.pid)

    def close(self):
        """Returns the exit code, or None if it does not exit"""
        ctypes.windll.user32.PostMessageW(ctypes.c_void_p(self.hwnd), 0x10, 0, 0)
        if ctypes.windll.kernel32.WaitForSingleObject(self.handle, 20000): return None
        code = ctypes.c_ulong()
        ctypes.windll.kernel32.GetExitCodeProcess(self.handle, ctypes.byref(code))
        return code.value


EXE  = 'skmcptest.exe'
x64  = machine(dll) == 0x8664
work.mkdir(parents=True, exist_ok=True)
if any(work.iterdir()): sys.exit('The work folder must be empty')
shutil.copy(dll, work / 'dxgi.dll')

vswhere = Path(os.environ['ProgramFiles(x86)']) / 'Microsoft Visual Studio' / 'Installer' / 'vswhere.exe'
vs = subprocess.check_output([vswhere, '-latest', '-prerelease', '-products', '*', '-requires',
                              'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'], text=True).strip()
(work / 'b.cmd').write_text(f'''@set "PATH={vswhere.parent};%PATH%"
@call "{vs}/VC/Auxiliary/Build/vcvarsall.bat" {"x64" if x64 else "x86"} >nul
@cl /nologo /utf-8 /O2 /MT "{Path(__file__).resolve().with_name("app.cpp")}" /Fe{EXE} >nul
''')
subprocess.check_call(['cmd', '/c', str(work / 'b.cmd')], cwd=work)

before = hashes()
game = Game()
check('game runs', bool(game.hwnd and game.handle))

# Protocol
s = Server('--allow', f'full:{EXE}')
r = s.ask('initialize', protocolVersion='2025-06-18', capabilities={}, clientInfo={'name': 't', 'version': '0'})
check('initialize', r['result']['protocolVersion'] == '2025-06-18', r)
check('unknown version gets a known one', s.ask('initialize', protocolVersion='1')['result']['protocolVersion'] == '2025-06-18')
s.raw('{"jsonrpc":"2.0","method":"notifications/initialized"}')
check('ping, and no reply to the notification', s.ask('ping')['result'] == {})
tools = s.ask('tools/list')['result']['tools']
check('tools have object schemas', len(tools) == 31 and all(t['inputSchema']['type'] == 'object' for t in tools), tools)
s.raw('nonsense')
check('bad JSON', json.loads(s.q.get(timeout=5))['error']['code'] == -32700)
s.raw('[1]')
check('bad request', json.loads(s.q.get(timeout=5))['error']['code'] == -32600)
check('unknown method', s.ask('nope')['error']['code'] == -32601)

# Without a game
for t, a in [('sk_snapshot', {}), ('sk_set', dict(name='TargetFPS', value='1')), ('sk_log', {}), ('sk_run', dict(command='x')), ('sk_live', dict(action='undo'))]:
    ok, r = s.tool(t, **a)
    check(f'{t} refuses before attaching', not ok and 'sk_attach' in r['error'], r)
ok, r = s.tool('sk_attach', game='nonexistent.exe'); check('no such game', not ok, r)
ok, r = s.tool('sk_attach', game=EXE, levle='full'); check('misspelt argument refused', not ok and 'levle' in r['error'], r)
ok, r = s.tool('sk_attach', game=EXE, level='god'); check('bad level refused', not ok, r)
for bad in ['framerate.cpp', 'C:\\x.txt', 'C:\\x" --pid 1 "y.cpp']:
    ok, r = s.tool('sk_live', action='check', file=bad); check(f'sk_live refuses {bad}', not ok and r['error'].startswith('file must'), r)
ok, r = s.tool('sk_games'); check('sk_games finds it', ok and any(g['pid'] == game.pid for g in r['processes']), r)
check('window title is UTF-8', any('\u00e9' in (g['window'] or '') for g in r['processes']), r)

# Observe
ok, r = s.tool('sk_attach', game=EXE)
check('attach', ok and r['level'] == 'observe' and r['bits'] == (64 if x64 else 32), r)
ok, r = s.tool('sk_attach', game=str(game.pid)); check('attach again by pid', ok, r)
t = time.time(); ok, snap = s.tool('sk_snapshot', variables=True)
check('snapshot', ok and snap['graphics']['device_api'] == 'D3D11' and snap['graphics']['swap_chain']['width'] > 0, snap)
check('snapshot: display, window, frames, variables', ok and snap['display']['area']['width'] > 0 and snap['window']['class'] == 'skmcptest'
      and snap['frames']['fps'] > 1 and len(snap['variables']) > 100, snap)
if ok: print(json.dumps({k: v for k, v in snap.items() if k not in ('variables', 'other_modules')}, indent=1)[:3500], len(json.dumps(snap)), 'bytes')
ok, r = s.tool('sk_get', names=['TargetFPS', 'GetUpdate', 'nope', 'TargetFPS 30'])
check('get', ok and r['found']['TargetFPS']['type'] == 'Float' and r['found']['GetUpdate']['kind'] == 'command'
      and r['not_registered'] == ['nope', 'TargetFPS 30'], r)
ok, r = s.tool('sk_get', filter='osd.*'); check('get by filter', ok and 10 < len(r['found']) < 80, r)
ok, r = s.tool('sk_log'); check('log list', ok and any(f['file'] == 'dxgi.log' for f in r['files']), r)
ok, r = s.tool('sk_log', file='dxgi.log', filter='special k', lines=3); check('log read', ok and 1 <= r['shown'] <= 3, r)
for bad in ['..\\dxgi.ini', 'dxgi.ini', 'C:\\x.log', 'a.log:b.log']:
    ok, r = s.tool('sk_log', file=bad); check(f'log refuses {bad}', not ok, r)
ok, r = s.tool('sk_set', name='TargetFPS', value='30'); check('set refused at observe', not ok and 'settings' in r['error'], r)
ok, r = s.tool('sk_run', command='mem i 0'); check('run refused at observe', not ok, r)
ok, r = s.tool('sk_restore'); check('restore refused at observe', not ok, r)
ok, r = s.tool('sk_live', action='undo', all=True); check('live patches refused at observe', not ok and 'full' in r['error'], r)

# Another client
s2 = Server('--allow', f'full:{EXE}')
ok, r = s2.tool('sk_attach', game=EXE); check('second client is told it is busy', not ok and 'Another' in r['error'], r)
s2.close()

# Settings
ok, r = s.tool('sk_attach', game=EXE, level='settings'); check('raise to settings', ok and r['level'] == 'settings', r)
ok, r = s.tool('sk_set', name='TargetFPS', value='abc'); check('not a number refused', not ok, r)
ok, r = s.tool('sk_set', name='TargetFPS', value='30 1'); check('trailing text refused', not ok, r)
ok, r = s.tool('sk_set', name='WaitForVBLANK', value='maybe'); check('not a Boolean refused', not ok, r)
ok, r = s.tool('sk_set', name='GetUpdate', value='1'); check('set of a command refused', not ok, r)
ok, r = s.tool('sk_set', name='TargetFPS 30\nx', value='1'); check('bad name refused', not ok, r)
ok, r = s.tool('sk_set', name='Display.RefreshRate', value='1'); check('risky variable needs full', not ok and 'full' in r['error'], r)
old = s.tool('sk_get', names=['TargetFPS'])[1]['found']['TargetFPS']['value']
ok, r = s.tool('sk_set', name='TargetFPS', value=47.123456); check('set', ok and r['before'] == old and r['after'].startswith('47.12'), r)
ok, r = s.tool('sk_set', name='TargetFPS', value=45); check('set again', ok and r['after'] == '45', r)
check('journal on disk', journal().exists() and json.loads(journal().read_text())[0]['before'] == old)
time.sleep(1.5)
ok, r = s.tool('sk_frames', ms=2000); check('frame rate follows', ok and 40 < r['fps'] < 50, r)
ok, r = s.tool('sk_snapshot'); check('snapshot lists the change', ok and r['changes'][0]['name'] == 'TargetFPS', r)
ok, r = s.tool('sk_run', command='mem i 0'); check('run refused at settings', not ok, r)
ok, r = s.tool('sk_restore'); check('restore', ok and r['restored'][0]['result'] == 'restored', r)
check('journal gone', not journal().exists())

# Undo on disconnect, by force and by detaching
s.tool('sk_set', name='TargetFPS', value='33.3')
s.p.kill(); s.p.wait(); time.sleep(1)
check('journal gone after the server was killed', not journal().exists())
s = Server('--allow', f'full:{EXE}')
ok, r = s.tool('sk_attach', game=EXE, level='full'); check('attach again (full)', ok, r)
check('undone', s.tool('sk_get', names=['TargetFPS'])[1]['found']['TargetFPS']['value'] == old)
s.tool('sk_set', name='TargetFPS', value='50')
ok, r = s.tool('sk_detach'); check('detach undoes', ok and r['restored'][0]['result'] == 'restored', r)
s.tool('sk_attach', game=EXE, level='full')
check('undone', s.tool('sk_get', names=['TargetFPS'])[1]['found']['TargetFPS']['value'] == old)

# Full
ok, r = s.tool('sk_run', command='mem s 0'); check('run', ok and '23117' in r['result'], r)
ok, r = s.tool('sk_run', command='mem i ffffffff00000000' if x64 else 'mem i 80000000'); print('      fault:', r)
ok, r = s.tool('sk_run', command='TargetFPS 20'); check('run refuses a variable', not ok and 'use set' in r['error'], r)
ok, r = s.tool('sk_get', names=['TargetFPS']); check('still alive', ok, r)

# Live patches need a build of Special K's tools\\livepatch.bat
ok, r = s.tool('sk_live', action='undo')
if dll.parent.parent.name == 'LivePatch':
    check('nothing to undo yet', not ok and 'nothing to undo' in r['error'], r)
    ok, r = s.tool('sk_live', action='status'); check('live patch status', ok and EXE in r['output'], r)
    ok, r = s.tool('sk_live', action='check', file=str(dll.parents[3] / 'src' / 'crc32.cpp'))
    check('live patch check', ok and 'No function changed' in r['output'], r)
    ok, r = s.tool('sk_live', action='check', file=str(dll.parents[3] / 'include' / 'SpecialK' / 'diagnostics' / 'live_patch.h'))
    check('live patch check of a header', ok and 'No function changed' in r['output'], r)
else: check('no live patches with this build', not ok, r)

# Keep, then changed by something else
s.tool('sk_set', name='TargetFPS', value='55')
ok, r = s.tool('sk_detach', keep_changes=True); check('detach keeping', ok and r['kept'][0]['changed_to'] == '55', r)
s.tool('sk_attach', game=EXE, level='settings')
check('kept', s.tool('sk_get', names=['TargetFPS'])[1]['found']['TargetFPS']['value'] == '55')
s.tool('sk_set', name='TargetFPS', value=old)
s.tool('sk_detach', keep_changes=True)

# Game closes with a change pending
s.tool('sk_attach', game=EXE, level='settings')
s.tool('sk_set', name='TargetFPS', value='44')
code = game.close()
check('game exits cleanly', code == 0, code)
ok, r = s.tool('sk_get', names=['TargetFPS']); check('reports the game closing', not ok, r)
check('journal kept', journal().exists())
s.close()

game = Game()
s = Server('--allow', f'full:{EXE}')
ok, r = s.tool('sk_attach', game=EXE, level='settings')
check('leftover reported', ok and r.get('leftover_changes', [{}])[0].get('changed_to') == '44', r)
print('      value saved by the game:', s.tool('sk_get', names=['TargetFPS'])[1]['found']['TargetFPS']['value'])
s.tool('sk_detach')
check('a leftover is not undone without asking', journal().exists())
s.tool('sk_attach', game=EXE, level='settings')
ok, r = s.tool('sk_restore'); check('leftover restored', ok and r['restored'][0]['result'] in ('restored', 'already back'), r)
check('journal gone', not journal().exists())
s.close()

# Without permission: the window must appear, and closing stdin must not hang the test
s = Server()
s.id += 1
s.raw(json.dumps({'jsonrpc': '2.0', 'id': s.id, 'method': 'tools/call', 'params': {'name': 'sk_attach', 'arguments': {'game': EXE, 'reason': 'test'}}}))
box = 0
for _ in range(50):
    time.sleep(.1)
    box = ctypes.windll.user32.FindWindowW('#32770', 'sk-devtools')
    if box: break
check('asks the user', bool(box))
if box: ctypes.windll.user32.PostMessageW(ctypes.c_void_p(box), 0x111, 7, 0)  # No
r = json.loads(s.q.get(timeout=10))['result']
check('a no is a no', r['isError'] and 'did not allow' in r['content'][0]['text'], r)
s.close()

# By hand
out = subprocess.run([MCP, '--allow', f'observe:{EXE}', 'call', EXE, 'sk_get', 'filter=TargetFPS'], capture_output=True, text=True)
check('call', out.returncode == 0 and 'TargetFPS' in out.stdout, out)
out = subprocess.run([MCP, '--allow', f'observe:{EXE}', 'call', EXE, 'sk_set', 'name=TargetFPS', 'value=30'], capture_output=True, text=True)
check('call cannot change settings', out.returncode == 1, out)

code = game.close()
check('game exits cleanly', code == 0, code)

if GLOBAL: check('global INIs unchanged', hashes() == before, [k for k, v in hashes().items() if before.get(k) != v])
print('FAILED' if failures else 'All passed', failures or '')
sys.exit(failures != 0)
