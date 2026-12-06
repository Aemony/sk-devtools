// Special K bridge (debugging aid).
//
// Loaded by SK as a plug-in, or into a running game by sk-attach. Serves one client
// (mcp/server.cpp) at a time on the named pipe \\.\pipe\sk-bridge-<pid>. Each message,
// both ways, is a 4-byte length and that many bytes of JSON.
//
// Settings changed through "set" are put back when the client disconnects, unless it
// asked to keep them, and so is memory written through "poke". docs/bridge.md describes this and the operations.
//
// The console structs below mirror include/SpecialK/command.h. They only match RELEASE
// builds of SK (std::string layout differs in Debug) and must be updated if the
// virtual function order or SK_ICommandResult changes there.

#define NOMINMAX

#include "../common/common.h"
#include "../common/json.hpp"

#include <d3d9.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <sddl.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <float.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32")

using json = nlohmann::json;

static const int   PROTOCOL    = 2;       // Must match mcp/server.cpp
static const DWORD MAX_MESSAGE = 4 << 20;

struct Result;

struct Var
{
  virtual ~Var () = 0;
  virtual int   getType         (void)                     const = 0;
  virtual void  getValueString  (char* out, unsigned* len) const = 0;
  virtual void* getValuePointer (void)                     const = 0;
};

enum VarType { V_FLOAT, V_DOUBLE, V_BOOL, V_BYTE, V_SHORT, V_INT, V_LONG, V_STRING, V_TYPES };

static const char* TYPE_NAMES [V_TYPES] = { "Float", "Double", "Boolean", "Byte", "Short",
                                            "Int", "LongInt", "String" };

struct Cmd
{
  virtual Result      execute (const char*) = 0;
  virtual ~Cmd () = 0;
  virtual const char* getHelp (void) = 0;
};

struct Result
{
  const Var*  var;
  const Cmd*  cmd;
  std::string word, args, result;
  int         status;
};

struct Proc
{
  virtual ~Proc () = 0;
  virtual Cmd*       FindCommand        (const char*)       = 0;
  virtual const Cmd* AddCommand         (const char*, Cmd*) = 0;
  virtual bool       RemoveCommand      (const char*)       = 0;
  virtual const Var* FindVariable       (const char*)       = 0;
  virtual const Var* AddVariable        (const char*, Var*) = 0;
  virtual bool       RemoveVariable     (const char*)       = 0;
  virtual Result     ProcessCommandLine (const char*)       = 0;
};

static Proc*         g_proc;
static HMODULE       g_sk;
static std::wstring  g_dir;
static SRWLOCK       g_lock = SRWLOCK_INIT;  // Held while a request runs
static volatile LONG g_stop;
static DWORD         g_worker_tid;           // Serves requests
static HANDLE        g_pipe = INVALID_HANDLE_VALUE;

static std::string utf8 (const std::wstring& w)
{
  std::string s (w.size () * 3 + 1, '\0');
  s.resize (WideCharToMultiByte (CP_UTF8, 0, w.c_str (), (int)w.size (), s.data (), (int)s.size (), nullptr, nullptr));
  return s;
}

static std::wstring module_path (HMODULE module)
{
  std::wstring path (4096, L'\0');
  path.resize (GetModuleFileNameW (module, path.data (), (DWORD)path.size ()));
  return path;
}

static std::string dump (const json& j)
{
  return j.dump (-1, ' ', false, json::error_handler_t::replace); // SK's text may not be UTF-8
}

// Everything asked of the bridge, and what came of it
static void audit (const std::string& line)
{
  if (FILE* f = _wfopen ((g_dir + L"\\sk-bridge.log").c_str (), L"ab"))
  {
    SYSTEMTIME t;
    GetLocalTime (&t);
    fprintf (f, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%lu] %s\r\n", t.wYear, t.wMonth, t.wDay,
               t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId (), line.c_str ());
    fclose (f);
  }
}

// ---- Console ----------------------------------------------------------------

struct Error { std::string text; };

static bool valid_name (const std::string& name)
{
  if (name.empty () || name.size () > 128) return false;
  for (unsigned char c : name) if (c <= ' ' || c >= 0x7F) return false; // A space would make it a command line
  return true;
}

static const Var* need_variable (const std::string& name)
{
  if (! valid_name (name))                   throw Error { "Not a valid name" };
  if (g_proc->FindCommand (name.c_str ()))   throw Error { name + " is a command, not a variable" };

  const Var* var = g_proc->FindVariable (name.c_str ());
  if (! var)                                 throw Error { name + " is not registered (names are case-sensitive)" };
  return var;
}

// The exact value, in a form that SK parses back to the same value. SK's own text
// for a float is rounded.
static std::string exact (const std::string& name, const Var* var)
{
  const void* p = var->getValuePointer ();
  char        s [64];

  if (p) switch (var->getType ())
  {
    case V_FLOAT: sprintf_s (s, "%.9g",  *(const float *)p);              return s;
    case V_BOOL:  return *(const bool *)p ? "true" : "false";
    case V_SHORT: sprintf_s (s, "%d",    *(const short *)p);              return s;
    case V_INT:   sprintf_s (s, "%d",    *(const int   *)p);              return s;
    case V_LONG:  sprintf_s (s, "%llu",  *(const unsigned long long *)p); return s;
  }

  return g_proc->ProcessCommandLine (name.c_str ()).result;
}

// SK turns text it cannot parse into 0, so refuse that here
static void check_value (int type, const std::string& v)
{
  auto any = [&](std::initializer_list <const char*> list)
  { for (auto s : list) if (_stricmp (s, v.c_str ()) == 0) return true; return false; };

  if (v.empty () || v.front () == ' ' || v.back () == ' ')
    throw Error { "The value must not be empty, or start or end with a space" };
  for (unsigned char c : v) if (c < ' ') throw Error { "The value has control characters" };

  const bool  op    = v.size () > 2 && (v.compare (0, 2, "+=") == 0 || v.compare (0, 2, "-=") == 0);
  const char* start = v.c_str () + (op ? 2 : 0);
  char*       end   = nullptr;
  errno             = 0;

  switch (type)
  {
    case V_BOOL:
      if (! any ({ "true", "1", "on", "false", "0", "off", "toggle", "~", "!" }))
        throw Error { "Not a Boolean: use true, false or toggle" };
      return;

    case V_SHORT: case V_INT: case V_LONG:
      if (any ({ "++", "inc", "next", "--", "dec", "prev", "+++", "cycle", "~" })) return;
      if (type == V_LONG) strtoull (start, &end, 0);
      else
      {
        const long long n   = strtoll (start, &end, 0),
                        top = type == V_SHORT ? 0x7FFF : 0x7FFFFFFF;
        if (n > top || n < -top - 1) errno = ERANGE;
      }
      break;

    case V_FLOAT:
      if (any ({ "++", "--", "~" })) return;
      {
        int n, d; char c;
        if (sscanf_s (v.c_str (), "%d/%d%c", &n, &d, &c, 1) == 2 && d != 0) return; // Fraction of the refresh rate
      }
      if (! _finite (strtof (start, &end))) errno = ERANGE;
      break;

    case V_STRING: // Some are copied into fixed buffers, unchecked
      if (v.size () > 31) throw Error { "Text longer than 31 characters is refused, as SK may not check its length" };
      return;

    default: throw Error { "Variables of this type cannot be set" };
  }

  if (errno || end == start || *end != '\0') throw Error { "Not a valid number: " + v };
}

// ---- Undo journal ------------------------------------------------------------

struct Change
{
  std::string name, before, last;
  bool        leftover;  // From an earlier run of the game
};

static std::vector <Change> g_changes;

static std::wstring journal_path (void) { return g_dir + L"\\sk-bridge.journal.json"; }

static json describe_changes (void)
{
  json list = json::array ();
  for (auto& c : g_changes)
    list.push_back ({ { "name", c.name }, { "before", c.before }, { "changed_to", c.last }, { "leftover", c.leftover } });
  return list;
}

// Replaces the file in one step, so a crash never leaves half of it
static bool save_journal (void)
{
  const std::wstring path = journal_path (), temp = path + L".tmp";

  if (g_changes.empty ())
    return DeleteFileW (path.c_str ()) || GetLastError () == ERROR_FILE_NOT_FOUND;

  FILE* f = _wfopen (temp.c_str (), L"wb");
  if (! f) return false;

  const std::string text = dump (describe_changes ());
  const bool        ok   = fwrite (text.data (), 1, text.size (), f) == text.size ();

  return fclose (f) == 0 && ok && MoveFileExW (temp.c_str (), path.c_str (), MOVEFILE_REPLACE_EXISTING);
}

static void load_journal (void)
{
  FILE* f = _wfopen (journal_path ().c_str (), L"rb");
  if (! f) return;

  std::string text;
  char        buf [4096];
  for (size_t n; (n = fread (buf, 1, sizeof (buf), f)) > 0;) text.append (buf, n);
  fclose (f);

  try
  {
    for (auto& c : json::parse (text))
      g_changes.push_back ({ c.at ("name"), c.at ("before"), c.at ("changed_to"), true });
  }
  catch (const std::exception&)
  {
    // Never overwrite the only record of the old values
    g_changes.clear ();
    MoveFileExW (journal_path ().c_str (), (journal_path () + L".damaged").c_str (), MOVEFILE_REPLACE_EXISTING);
    audit ("the journal could not be read; kept as .damaged");
  }
}

// Puts back one change; says what happened
static json undo (const Change& c)
{
  json r = { { "name", c.name }, { "before", c.before } };

  auto say = [&](const char* what) { r ["result"] = what; return r; };

  if (! valid_name (c.name) || g_proc->FindCommand (c.name.c_str ()))
    return say ("failed: not a variable");

  const Var* var = g_proc->FindVariable (c.name.c_str ());
  if (! var)
    return say ("failed: not registered at the moment");

  std::string now = exact (c.name, var);

  if (now == c.before)
    return say ("already back");

  if (now != c.last)
  {
    r ["now"] = now;
    return say ("skipped: something else has changed it since");
  }

  if (c.before.empty ())
    return say ("failed: the console cannot set empty text");

  g_proc->ProcessCommandLine ((c.name + " " + c.before).c_str ());
  now = exact (c.name, var);

  if (now == c.before)
    return say ("restored");

  r ["now"] = now;
  return say ("failed: the value did not change back");
}

// Undoes changes, the newest first, and drops those that are done with. An entry
// that failed stays, so that it can be tried again.
static json undo_all (bool leftovers, const std::vector <std::string>* only)
{
  json report = json::array ();

  for (size_t i = g_changes.size (); i-- > 0;)
  {
    const Change c = g_changes [i];

    if (only && std::find (only->begin (), only->end (), c.name) == only->end ()) continue;
    if (c.leftover && ! leftovers)                                                continue;

    json r = undo (c);
    if (r ["result"].get <std::string> ().compare (0, 6, "failed") != 0)
      g_changes.erase (g_changes.begin () + i);
    report.push_back (r);
  }

  if (! save_journal ())
    report.push_back ({ { "name", "-" }, { "result", "failed: could not save the journal" } });
  return report;
}

// ---- Memory -------------------------------------------------------------------

// Writes to the game's memory. Only in this process, as they end with it.
struct Patch
{
  uintptr_t          address;
  std::vector <BYTE> before, last;
  bool               code = false;   // Written while the game's other threads were paused (patch.inl)
  uintptr_t          stub = 0;       // sk_patch: where the jump at address leads
  size_t             stub_size = 0;
};

static std::vector <Patch> g_patches;

// patch.inl
static bool write_code (uintptr_t address, const std::vector <BYTE>& bytes, std::string* why);

// No C++ objects in here, so that SEH is usable
static bool guarded_copy (void* to, const void* from, size_t bytes)
{
  __try
  {
    // In one go where the processor can do that, as the game may be using it
    switch (bytes)
    {
      case 1:  *(volatile BYTE      *)to = *(const volatile BYTE      *)from; break;
      case 2:  *(volatile WORD      *)to = *(const volatile WORD      *)from; break;
      case 4:  *(volatile DWORD     *)to = *(const volatile DWORD     *)from; break;
#ifdef _WIN64
      case 8:  *(volatile ULONGLONG *)to = *(const volatile ULONGLONG *)from; break;
#endif
      default: memcpy (to, from, bytes);
    }
    return true;
  }
  __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool peek (uintptr_t address, std::vector <BYTE>& bytes)
{
  return guarded_copy (bytes.data (), (const void *)address, bytes.size ());
}

static bool poke (uintptr_t address, const std::vector <BYTE>& bytes)
{
  MEMORY_BASIC_INFORMATION info = { };
  if (! VirtualQuery ((const void *)address, &info, sizeof (info)) || info.State != MEM_COMMIT ||
      (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
      address + bytes.size () > (uintptr_t)info.BaseAddress + info.RegionSize)
    return false;

  const DWORD writable   = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY,
              executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  const bool  change     = ! (info.Protect & writable);

  DWORD old = 0;
  if (change && ! VirtualProtect ((void *)address, bytes.size (),
                                    (info.Protect & executable) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old))
    return false;

  const bool ok = guarded_copy ((void *)address, bytes.data (), bytes.size ());

  if (change) VirtualProtect ((void *)address, bytes.size (), old, &old);
  if (info.Protect & executable) FlushInstructionCache (GetCurrentProcess (), (const void *)address, bytes.size ());
  return ok;
}

static std::string hex (const std::vector <BYTE>& bytes)
{
  std::string s;
  char        c [4];
  for (BYTE b : bytes) { sprintf_s (c, "%02x", b); s += c; }
  return s;
}

static std::vector <BYTE> unhex (const std::string& s)
{
  if (s.empty () || s.size () % 2 || s.size () > 512 || s.find_first_not_of ("0123456789abcdefABCDEF") != std::string::npos)
    throw Error { "Between 1 and 256 bytes can be written at a time" };

  std::vector <BYTE> bytes;
  for (size_t i = 0; i < s.size (); i += 2) bytes.push_back ((BYTE)strtoul (s.substr (i, 2).c_str (), nullptr, 16));
  return bytes;
}

static std::string address_text (uintptr_t a)
{
  char s [32];
  sprintf_s (s, "0x%llx", (unsigned long long)a);
  return s;
}

static json describe_patches (void)
{
  json list = json::array ();
  for (auto& p : g_patches)
  {
    json j = { { "address", address_text (p.address) }, { "before", hex (p.before) }, { "changed_to", hex (p.last) } };
    if (p.stub) j ["stub"] = address_text (p.stub);
    list.push_back (j);
  }
  return list;
}

// Puts memory back, the newest first. What failed stays, so that it can be tried again.
static json undo_patches (void)
{
  json report = json::array ();

  for (size_t i = g_patches.size (); i-- > 0;)
  {
    const Patch p   = g_patches [i];
    json        r   = { { "address", address_text (p.address) }, { "before", hex (p.before) } };
    std::vector <BYTE> now (p.before.size ());
    bool        done = true;

    if (! peek (p.address, now))                                  { r ["result"] = "failed: not readable any more"; done = false; }
    else if (now == p.before)                                       r ["result"] = "already back";
    else if (now != p.last)                                       { r ["result"] = "skipped: something else has changed it since"; r ["now"] = hex (now); }
    else if (! (p.code ? write_code (p.address, p.before, nullptr) : poke (p.address, p.before)) || ! peek (p.address, now) || now != p.before)
                                                                  { r ["result"] = "failed: the memory did not change back"; done = false; }
    else                                                            r ["result"] = "restored";

    if (done) g_patches.erase (g_patches.begin () + i);
    report.push_back (r);
  }
  return report;
}

static json op_poke (const json& q)
{
  std::vector <Patch> todo;

  // All of it is checked before any of it is written
  for (auto& w : q.at ("writes"))
  {
    Patch p;
    const unsigned long long a = strtoull (w.at ("address").get <std::string> ().c_str (), nullptr, 16);
    p.address = (uintptr_t)a;
    p.last    = unhex (w.at ("bytes"));
    p.code    = w.value ("code", false);
    p.before.resize (p.last.size ());

    if (a != p.address || ! peek (p.address, p.before)) throw Error { "Not readable: " + address_text (p.address) + ". Nothing was written" };

    for (auto* list : { &g_patches, &todo })
      for (auto& o : *list)
        if (p.address < o.address + o.last.size () && o.address < p.address + p.last.size () &&
            (list == &todo || o.address != p.address || o.last.size () != p.last.size ()))
          throw Error { "The write at " + address_text (p.address) + " overlaps another one of a different address or size. "
                        "Nothing was written" };
    todo.push_back (p);
  }

  if (todo.empty () || todo.size () + g_patches.size () > 1000) throw Error { "Too many writes, or none" };

  json out = json::array ();
  for (auto& p : todo)
  {
    json r = { { "address", address_text (p.address) }, { "before", hex (p.before) } };

    auto it = std::find_if (g_patches.begin (), g_patches.end (), [&](const Patch& o) { return o.address == p.address; });
    const bool ours = it == g_patches.end ();
    if (ours) { g_patches.push_back (p); it = g_patches.end () - 1; }

    std::string why;
    if (! (p.code ? write_code (p.address, p.last, &why) : poke (p.address, p.last)))
    {
      if (ours) g_patches.erase (it);
      r ["error"] = "Could not write" + (why.empty () ? std::string () : " (" + why + ")") + "; earlier writes of this call stand";
      out.push_back (r);
      break;
    }

    it->last = p.last;
    it->code |= p.code;

    std::vector <BYTE> after (p.last.size ());
    if (peek (p.address, after)) r ["after"] = hex (after);
    if (it->last == it->before) g_patches.erase (it);
    out.push_back (r);
  }
  return { { "writes", out } };
}

static json op_unpoke (const json&) { return { { "restored", undo_patches () } }; }

// ---- Operations ---------------------------------------------------------------

static json op_get (const json& q)
{
  json out = json::object ();

  for (auto& n : q.at ("names"))
  {
    const std::string name = n.get <std::string> ();

    if (! valid_name (name)) continue;

    if (Cmd* cmd = g_proc->FindCommand (name.c_str ()))
    {
      const char* help = cmd->getHelp ();
      out [name] = { { "kind", "command" }, { "help", help ? help : "" } };
    }
    else if (const Var* var = g_proc->FindVariable (name.c_str ()))
    {
      const int t = var->getType ();
      out [name] = { { "kind", "variable" }, { "type", t >= 0 && t < V_TYPES ? TYPE_NAMES [t] : "?" },
                     { "value", exact (name, var) } };
    }
  }

  return { { "found", out } };
}

static json op_set (const json& q)
{
  const std::string name = q.at ("name"), value = q.at ("value");
  const Var*        var  = need_variable (name);

  check_value (var->getType (), value);

  const std::string before = exact (name, var);

  auto it   = std::find_if (g_changes.begin (), g_changes.end (), [&](const Change& c) { return c.name == name; });
  bool ours = false;

  if (it == g_changes.end ())
  {
    g_changes.push_back ({ name, before, before, false });
    it   = g_changes.end () - 1;
    ours = true;
  }

  // On disk first: if the game crashes over this, the old value is still known
  if (! save_journal ())
  {
    if (ours) g_changes.pop_back ();
    throw Error { "Could not write the undo journal, so nothing was changed" };
  }

  g_proc->ProcessCommandLine ((name + " " + value).c_str ());

  const std::string after = exact (name, var);

  it->last     = after;
  it->leftover = false;
  if (after == it->before) g_changes.erase (it);

  json r = { { "name", name }, { "before", before }, { "after", after } };
  if (after == before)   r ["note"]    = "The value did not change: it already was that, is out of range, or applies later";
  if (! save_journal ()) r ["warning"] = "The undo journal could not be updated";
  return r;
}

static json op_run (const json& q)
{
  const std::string line = q.at ("line"), word = line.substr (0, line.find (' '));

  for (unsigned char c : line) if (c < ' ') throw Error { "The command has control characters" };

  if (! valid_name (word) || ! g_proc->FindCommand (word.c_str ()))
    throw Error { g_proc->FindVariable (word.c_str ()) ? word + " is a variable: use set" : word + " is not a command" };

  const Result r = g_proc->ProcessCommandLine (line.c_str ());

  return { { "status", r.status }, { "result", r.result } };
}

// ---- Frame recorder: when each frame was seen, on its own thread, while stacks are sampled or files traced ----

enum { RECORD_STACKS = 1, RECORD_FILES = 2 };

static struct FrameRecorder
{
  SRWLOCK                           lock  = SRWLOCK_INIT;
  HANDLE                            thread = nullptr;
  DWORD                             tid    = 0;
  volatile LONG                     stop   = 0;
  LONG                              owners = 0;            // RECORD_*: who still needs it. Only the bridge's thread changes it
  LONGLONG                          until  = 0;            // QPC: stops by itself then
  std::vector <unsigned long long>  stamps;                // QPC when the count was seen to change
  unsigned long long                missed = 0;            // Frames that came between two looks
} g_rec;

static DWORD WINAPI record_frames (void*)
{
  auto frames = (unsigned long long (__stdcall*)(void))GetProcAddress (g_sk, "SK_GetFramesDrawn");
  HANDLE timer = CreateWaitableTimerExW (nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  unsigned long long seen = frames ();
  LARGE_INTEGER      last;   // The last look that still saw the old count: a frame began after it
  QueryPerformanceCounter (&last);
  for (;;)
  {
    if (timer)
    {
      LARGE_INTEGER due;
      due.QuadPart = -2500;
      if (SetWaitableTimer (timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject (timer, 5);
    }
    else Sleep (1);

    const unsigned long long n = frames ();
    LARGE_INTEGER now;
    QueryPerformanceCounter (&now);
    AcquireSRWLockExclusive (&g_rec.lock);
    if (n != seen)
    {
      // The game's work right after Present belongs to the new frame: the boundary is the look before
      if (g_rec.stamps.size () < (1u << 20)) g_rec.stamps.push_back ((unsigned long long)last.QuadPart);
      if (n - seen > 1) g_rec.missed += n - seen - 1;
      seen = n;
    }
    last = now;
    const bool done = g_rec.stop || now.QuadPart >= g_rec.until;
    ReleaseSRWLockExclusive (&g_rec.lock);
    if (done) break;
  }
  if (timer) CloseHandle (timer);
  return 0;
}

// From the bridge's thread only
static void record_end (void)
{
  if (! g_rec.thread) return;
  InterlockedExchange (&g_rec.stop, 1);
  WaitForSingleObject (g_rec.thread, INFINITE);
  CloseHandle (g_rec.thread);
  g_rec.thread = nullptr;
  g_rec.tid    = 0;
}

static bool record_running (void) { return g_rec.thread && WaitForSingleObject (g_rec.thread, 0) == WAIT_TIMEOUT; }

static void record_start (LONG owner, int ms)
{
  if (! GetProcAddress (g_sk, "SK_GetFramesDrawn")) throw Error { "This Special K does not export SK_GetFramesDrawn" };
  LARGE_INTEGER now, f;
  QueryPerformanceCounter   (&now);
  QueryPerformanceFrequency (&f);
  const LONGLONG until = now.QuadPart + (LONGLONG)ms * f.QuadPart / 1000;

  if (record_running ())
  {
    AcquireSRWLockExclusive (&g_rec.lock);
    g_rec.until  = std::max (g_rec.until, until);
    g_rec.owners |= owner;
    ReleaseSRWLockExclusive (&g_rec.lock);
    return;
  }
  record_end ();
  g_rec.stamps.clear ();
  g_rec.stamps.reserve (1 << 14);
  g_rec.missed = 0;
  g_rec.stop   = 0;
  g_rec.until  = until;
  g_rec.owners = owner;
  g_rec.thread = CreateThread (nullptr, 0, record_frames, nullptr, 0, &g_rec.tid);
  if (! g_rec.thread) throw Error { "Could not start a thread" };
}

// What was recorded so far; stops when nobody needs it any more
static std::vector <unsigned long long> record_take (LONG owner, bool done, unsigned long long* missed)
{
  AcquireSRWLockExclusive (&g_rec.lock);
  std::vector <unsigned long long> s = g_rec.stamps;
  if (missed) *missed = g_rec.missed;
  if (done) g_rec.owners &= ~owner;
  const bool nobody = g_rec.owners == 0;
  ReleaseSRWLockExclusive (&g_rec.lock);
  if (done && nobody) record_end ();
  return s;
}

static json op_frames (const json& q)
{
  auto frames = (unsigned long long (__stdcall*)(void))GetProcAddress (g_sk, "SK_GetFramesDrawn");
  if (! frames) throw Error { "This Special K does not export SK_GetFramesDrawn" };

  // Only the count: a watch asks for it a few times a second, to tell whether the game still draws
  if (q.value ("now", false)) return { { "frames_drawn", frames () } };

  // When each frame was seen, in QPC units, recorded on another thread while sk-mcp samples stacks
  if (q.contains ("record"))
  {
    const std::string what = q.value ("record", "");
    if (what == "start")
    {
      record_start (RECORD_STACKS, std::clamp (q.value ("ms", 10000), 100, 130000));
      return { { "recording", true } };
    }
    if (what == "stop")
    {
      unsigned long long missed = 0;
      LARGE_INTEGER f, now;
      QueryPerformanceFrequency (&f);
      QueryPerformanceCounter   (&now);
      return { { "stamps", record_take (RECORD_STACKS, true, &missed) }, { "missed", missed }, { "frequency", f.QuadPart },
               { "now", now.QuadPart } };
    }
    throw Error { "record must be start or stop" };
  }

  const int  ms    = std::clamp (q.value ("ms", 1000), 100, 10000);
  const bool times = q.value ("times", false);

  LARGE_INTEGER a, b, f;
  QueryPerformanceFrequency (&f);
  if (times)
  {
    // Looks at the counter often, rather than hooking anything: good to about the time between two looks
    HANDLE timer = CreateWaitableTimerExW (nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    std::vector <std::pair <double, double>> list; // When, and how long
    std::vector <double> gaps;
    unsigned long long   seen = frames ();
    int                  missed = 0;
    LARGE_INTEGER        start, last, look, now;
    QueryPerformanceCounter (&start);
    last = look = start;
    bool begun = false;
    auto in_ms = [&](const LARGE_INTEGER& x, const LARGE_INTEGER& y) { return (double)(y.QuadPart - x.QuadPart) * 1000 / (double)f.QuadPart; };

    for (;;)
    {
      if (timer)
      {
        LARGE_INTEGER due;
        due.QuadPart = -2500;
        if (SetWaitableTimer (timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject (timer, 5);
      }
      else SwitchToThread ();

      const unsigned long long n = frames ();
      QueryPerformanceCounter (&now);
      gaps.push_back (in_ms (look, now));
      look = now;
      if (n != seen)
      {
        if (begun && list.size () < 20000)
        {
          list.push_back ({ in_ms (start, last), in_ms (last, now) });
          if (n - seen > 1) missed += (int)(n - seen - 1);
        }
        begun = true;
        seen  = n;
        last  = now;
      }
      if (in_ms (start, now) >= ms) break;
    }
    if (timer) CloseHandle (timer);

    auto slow = list;
    std::sort (slow.begin (), slow.end (), [](auto& x, auto& y) { return x.second > y.second; });
    std::sort (gaps.begin (), gaps.end ());

    auto short_of = [](double v) { return (double)(long long)(v * 100 + .5) / 100; };
    json worst = json::array (), p = json::object ();
    for (size_t i = 0; i < slow.size () && i < 10; ++i) worst.push_back ({ { "at_ms", short_of (slow [i].first) }, { "ms", short_of (slow [i].second) } });
    if (! slow.empty ())
    {
      auto at = [&](double share) { return short_of (slow [std::min (slow.size () - 1, (size_t)(share * (double)slow.size ()))].second); };
      double sum = 0;
      for (auto& x : slow) sum += x.second;
      p = { { "average", short_of (sum / (double)slow.size ()) }, { "least", short_of (slow.back ().second) }, { "median", at (.5) },
            { "p95", at (.05) }, { "p99", at (.01) }, { "most", short_of (slow.front ().second) } };
    }
    const double s = in_ms (start, now) / 1000;
    json r = { { "frames", list.size () }, { "seconds", s }, { "fps", slow.empty () ? 0 : (double)(list.size () + missed) / s }, { "ms", p }, { "slowest", worst },
             { "seen_together", missed }, { "accuracy_ms", gaps.empty () ? 0 : short_of (gaps [gaps.size () * 99 / 100]) } };
    if (missed > (int)list.size () / 20) r ["note"] = "Many frames came too fast to tell them apart: their times are not real. Only long ones are";
    return r;
  }

  QueryPerformanceCounter   (&a);
  const unsigned long long first = frames ();
  do // Special K hooks Sleep, and can return from it early
  {
    Sleep (10);
    QueryPerformanceCounter (&b);
  }
  while ((b.QuadPart - a.QuadPart) * 1000 < ms * f.QuadPart);
  const unsigned long long drawn = frames () - first;
  QueryPerformanceCounter   (&b);

  const double s = (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
  return { { "frames", drawn }, { "seconds", s }, { "fps", drawn / s }, { "total_frames", first + drawn } };
}

static const char* format_name (DXGI_FORMAT f)
{
  switch (f)
  {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:  return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R10G10B10A2_UNORM:   return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R11G11B10_FLOAT:     return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R8G8B8A8_UNORM:      return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM:      return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    default:                              return "other";
  }
}

// These are SK's own pointers with no reference held for us, so the game could destroy
// the objects at that very moment. run_guarded catches most of that, not all.
static json op_graphics (const json&)
{
  auto get = [](std::initializer_list <const char*> names) -> IUnknown*
  {
    for (auto n : names)
      if (auto f = (IUnknown* (__stdcall*)(void))GetProcAddress (g_sk, n)) return f ();
    return nullptr;
  };

  json r = { { "device_api", nullptr } };

  if (IUnknown* device = get ({ "SK_Render_GetDevice" }))
  {
    auto is = [&](REFIID iid)
    {
      IUnknown* p = nullptr;
      if (FAILED (device->QueryInterface (iid, (void **)&p)) || ! p) return false;
      p->Release ();
      return true;
    };

    const std::string api = is (__uuidof (ID3D12Device))     ? "D3D12" :
                            is (__uuidof (ID3D11Device))     ? "D3D11" :
                            is (__uuidof (ID3D10Device))     ? "D3D10" :
                            is (__uuidof (IDirect3DDevice9)) ? "D3D9"  : "unknown";
    r ["device_api"] = api;

    ID3D11Device* d3d11 = nullptr;
    if (api == "D3D11" && SUCCEEDED (device->QueryInterface (&d3d11)) && d3d11)
    {
      char level [16], removed [16];
      sprintf_s (level,   "0x%x",   d3d11->GetFeatureLevel ());
      sprintf_s (removed, "0x%08lx", d3d11->GetDeviceRemovedReason ());
      r ["feature_level"]         = level;
      r ["device_removed_reason"] = removed;
      r ["debug_layer"]           = (d3d11->GetCreationFlags () & D3D11_CREATE_DEVICE_DEBUG) != 0;
      d3d11->Release ();
    }
  }

  IUnknown* chain = get ({ "?SK_Render_GetSwapChain@@YAPEAUIUnknown@@XZ",  // x64
                           "?SK_Render_GetSwapChain@@YGPAUIUnknown@@XZ",   // 32-bit
                           "SK_Render_GetSwapChain" });
  IDXGISwapChain* dxgi = nullptr;

  if (chain && SUCCEEDED (chain->QueryInterface (&dxgi)) && dxgi)
  {
    DXGI_SWAP_CHAIN_DESC d = { };

    if (SUCCEEDED (dxgi->GetDesc (&d)))
    {
      static const char* effects [] = { "Discard", "Sequential", "?", "FlipSequential", "FlipDiscard" };

      r ["swap_chain"] = {
        { "width",   d.BufferDesc.Width }, { "height", d.BufferDesc.Height },
        { "format",  format_name (d.BufferDesc.Format) }, { "format_id", (int)d.BufferDesc.Format },
        { "buffers", d.BufferCount },      { "samples", d.SampleDesc.Count },
        { "effect",  (unsigned)d.SwapEffect < 5 ? effects [d.SwapEffect] : "?" },
        { "windowed", d.Windowed != 0 },   { "flags",   d.Flags },
        { "allow_tearing", (d.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)                   != 0 },
        { "waitable",      (d.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0 } };
    }

    dxgi->Release ();
  }

  return r;
}

// Text only, with a limit on how often, so that it cannot get in the player's way
static json op_notify (const json& q)
{
  auto create = (int (__stdcall*)(const char*, int, const char*, const char*, DWORD))GetProcAddress (g_sk, "SKX_CreateNotification");
  if (! create) throw Error { "This Special K cannot show notifications for tools (it does not export SKX_CreateNotification)" };

  auto clean = [](std::string s, size_t most)
  {
    if (s.size () > most)
    {
      s.resize (most);
      while (! s.empty () && (s.back () & 0xC0) == 0x80) s.pop_back (); // Not half a character
      if (! s.empty () && (s.back () & 0x80)) s.pop_back ();
    }
    for (auto& c : s) if ((unsigned char)c < ' ' && c != '\n') c = ' ';
    return s;
  };

  const std::string id   = "sk-devtools." + clean (q.value ("id", "note"), 40), title = clean (q.at ("title"), 80), text = clean (q.at ("text"), 400);
  const int         type = std::clamp (q.value ("type", 3), 0, 4), ms = std::clamp (q.value ("ms", 8000), 500, 60000);

  static std::vector <ULONGLONG> times;
  const ULONGLONG now = GetTickCount64 ();
  std::erase_if (times, [&](ULONGLONG t) { return now - t > 10000; });
  if (times.size () >= 20) throw Error { "Too many notifications in a short time" };
  times.push_back (now);

  const int r = create (id.c_str (), type, title.c_str (), text.c_str (), (DWORD)ms);
  if (r == 0) throw Error { "Special K refused the notification" };
  return { { "shown", r == 1 }, { "silenced", r == -1 } };
}

static json op_hello (const json&)
{
  auto role = (unsigned (__stdcall*)(void))GetProcAddress (g_sk, "SK_GetDLLRole");
  auto hwnd = (HWND     (__stdcall*)(void))GetProcAddress (g_sk, "SK_GetGameWindow");

  return { { "protocol", PROTOCOL }, { "pid", GetCurrentProcessId () }, { "bits", (int)sizeof (void *) * 8 },
           { "exe",    utf8 (module_path (nullptr)) }, { "sk_dll", utf8 (module_path (g_sk)) },
           { "config", utf8 (g_dir) },                 { "sk_role", role ? role () : 0 },
           { "hwnd",   hwnd ? (unsigned long long)(uintptr_t)hwnd () : 0 },
           { "changes", describe_changes () }, { "memory_changes", describe_patches () },
           { "features", { "breakpoint", "stub", "code_write" } } };
}

static json op_restore (const json& q)
{
  std::vector <std::string> names;
  const bool some = q.contains ("names");
  if (some) names = q.at ("names").get <std::vector <std::string>> ();

  json r = { { "restored", undo_all (true, some ? &names : nullptr) } };
  if (! some && ! g_patches.empty ()) r ["memory_restored"] = undo_patches ();
  return r;
}

// Accepts the changes: they stay when the client goes
static json op_keep (const json&)
{
  const json kept = describe_changes (), memory = describe_patches ();
  g_changes.clear ();
  g_patches.clear ();
  if (! save_journal ()) throw Error { "Could not update the undo journal" };
  return { { "kept", kept }, { "memory_kept", memory } };
}

#include "trace.inl"
#include "code.inl"
#include "guard.inl"
#include "io.inl"
#include "patch.inl"
#include "breakpoint.inl"

static json execute (const json& q)
{
  const std::string op = q.at ("op");

  if (op == "hello")    return op_hello    (q);
  if (op == "get")      return op_get      (q);
  if (op == "set")      return op_set      (q);
  if (op == "run")      return op_run      (q);
  if (op == "frames")   return op_frames   (q);
  if (op == "graphics") return op_graphics (q);
  if (op == "restore")  return op_restore  (q);
  if (op == "keep")     return op_keep     (q);
  if (op == "poke")     return op_poke     (q);
  if (op == "unpoke")   return op_unpoke   (q);
  if (op == "notify")   return op_notify   (q);
  if (op == "trace")    return op_trace    (q);
  if (op == "code")     return op_code     (q);
  if (op == "guard")    return op_guard    (q);
  if (op == "files")    return op_files    (q);
  if (op == "stub")     return op_stub     (q);
  if (op == "breakpoint") return op_breakpoint (q);

  throw Error { "Unknown operation " + op };
}

static void run (const std::string& request, std::string* reply)
{
  json r;

  try
  {
    r = execute (json::parse (request));
    r ["ok"] = true;
  }
  catch (const Error& e)          { r = { { "ok", false }, { "error", e.text   } }; }
  catch (const std::exception& e) { r = { { "ok", false }, { "error", e.what () } }; }

  *reply = dump (r);
}

// No C++ objects in here, so that SEH is usable
static DWORD run_guarded (const std::string* request, std::string* reply)
{
  __try                                { run (*request, reply); return 0; }
  __except (EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode (); }
}

static void undo_on_disconnect (void)
{
  const json report = undo_all (false, nullptr);
  if (! report.empty ()) audit ("undone on disconnect: " + dump (report));

  const json memory = undo_patches ();
  if (! memory.empty ()) audit ("memory undone on disconnect: " + dump (memory));

  if (! g_trace_slots.empty ()) audit ("trace undone on disconnect: " + dump (trace_unpatch ()));

  if (g_io.hooked) { io_unhook (); audit ("file trace undone on disconnect"); }
  if (bp_active ()) audit ("breakpoint removed on disconnect: " + dump (bp_end ()));
  record_end ();
}

static void undo_guarded (void)
{
  __try                                { undo_on_disconnect (); }
  __except (EXCEPTION_EXECUTE_HANDLER) { }
}

// ---- Pipe ---------------------------------------------------------------------

static bool transfer (bool write, void* data, DWORD bytes)
{
  for (BYTE* p = (BYTE *)data; bytes;)
  {
    DWORD n = 0;
    if (! (write ? WriteFile (g_pipe, p, bytes, &n, nullptr) : ReadFile (g_pipe, p, bytes, &n, nullptr)) || ! n)
      return false;
    p += n; bytes -= n;
  }
  return true;
}

static void serve (void)
{
  for (DWORD size; ! g_stop && transfer (false, &size, sizeof (size)) && size <= MAX_MESSAGE;)
  {
    std::string request (size, '\0'), reply;
    if (! transfer (false, request.data (), size)) break;

    AcquireSRWLockExclusive (&g_lock);

    if (g_stop) reply = "{\"ok\":false,\"error\":\"Special K is shutting down\"}";
    else if (const DWORD code = run_guarded (&request, &reply))
    {
      char s [128];
      sprintf_s (s, "{\"ok\":false,\"error\":\"Exception %08lX in the game; it may be unstable now\"}", code);
      reply = s;
    }

    ReleaseSRWLockExclusive (&g_lock);

    // Reads that are repeated often (a watch's, a stack walk's) are only logged when they fail. Never anything that changes something
    const bool quiet = (request.find ("\"op\":\"get\"")    != std::string::npos || request.find ("\"op\":\"code\"") != std::string::npos ||
                        request.find ("\"op\":\"guard\"") != std::string::npos ||
                        (request.find ("\"op\":\"breakpoint\"") != std::string::npos && request.find ("\"action\":\"read\"") != std::string::npos) ||
                        request.find ("\"op\":\"frames\"") != std::string::npos) &&
                       request.find ("\"quiet\":true") != std::string::npos &&
                       reply.find   ("\"ok\":true")  != std::string::npos;
    if (! quiet) audit (request + " -> " + (reply.size () > 600 ? reply.substr (0, 600) + "..." : reply));

    DWORD length = (DWORD)reply.size ();
    if (! transfer (true, &length, sizeof (length)) || ! transfer (true, reply.data (), length)) break;
  }
}

static DWORD WINAPI worker (void*)
{
  g_worker_tid = GetCurrentThreadId ();
  while (! g_stop)
  {
    if (ConnectNamedPipe (g_pipe, nullptr) || GetLastError () == ERROR_PIPE_CONNECTED)
    {
      audit ("client connected");
      serve ();

      AcquireSRWLockExclusive (&g_lock);
      if (! g_stop) undo_guarded (); // Before the next client can connect
      ReleaseSRWLockExclusive (&g_lock);

      audit ("client disconnected");
    }
    else Sleep (200);

    DisconnectNamedPipe (g_pipe);
  }

  return 0;
}

// Only for the user running the game, never over the network, and for nothing with
// less privilege than the game.
static bool create_pipe (void)
{
  HANDLE token = nullptr;
  if (! OpenProcessToken (GetCurrentProcess (), TOKEN_QUERY, &token)) return false;

  BYTE    user [256], label [256];
  DWORD   n;
  wchar_t sddl [512], name [64];
  LPWSTR  sid = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;

  if (GetTokenInformation (token, TokenUser, user, sizeof (user), &n) &&
      GetTokenInformation (token, TokenIntegrityLevel, label, sizeof (label), &n) &&
      ConvertSidToStringSidW (((TOKEN_USER *)user)->User.Sid, &sid))
  {
    PSID        il  = ((TOKEN_MANDATORY_LABEL *)label)->Label.Sid;
    const DWORD rid = *GetSidSubAuthority (il, (DWORD)*GetSidSubAuthorityCount (il) - 1);

    swprintf_s (sddl, L"D:P(A;;GRGW;;;%s)S:(ML;;NWNRNX;;;%s)", sid, rid >= SECURITY_MANDATORY_HIGH_RID ? L"HI" : L"ME");
    swprintf_s (name, L"\\\\.\\pipe\\sk-bridge-%lu", GetCurrentProcessId ());

    if (ConvertStringSecurityDescriptorToSecurityDescriptorW (sddl, SDDL_REVISION_1, &sd, nullptr))
    {
      SECURITY_ATTRIBUTES sa = { sizeof (sa), sd, FALSE };
      g_pipe = CreateNamedPipeW (name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                 1, 65536, 65536, 0, &sa);
      LocalFree (sd);
    }
    LocalFree (sid);
  }

  CloseHandle (token);
  return g_pipe != INVALID_HANDLE_VALUE;
}

// ---- Start and stop -------------------------------------------------------------

// One bridge per process, also when two copies of this DLL are loaded. Returns
// a handle to keep open while the bridge runs, or null if one is running.
static HANDLE claim_process (void)
{
  wchar_t name [64];
  swprintf_s (name, L"Local\\sk-bridge-%lu", GetCurrentProcessId ());

  HANDLE mutex = CreateMutexW (nullptr, FALSE, name);

  if (mutex && GetLastError () == ERROR_ALREADY_EXISTS)
  {
    CloseHandle (mutex);
    mutex = nullptr;
  }

  return mutex;
}

static bool start (HMODULE hSpecialK)
{
  auto get_proc = (Proc*          (__stdcall*)(void))GetProcAddress (hSpecialK, "SK_GetCommandProcessor");
  auto get_path = (const wchar_t* (__stdcall*)(void))GetProcAddress (hSpecialK, "SK_GetConfigPath");

  if (! get_proc || ! get_path)
    return false;

  const wchar_t* path = get_path ();

  g_sk   = hSpecialK;
  g_proc = get_proc ();
  g_dir  = path ? path : L"";

  while (! g_dir.empty () && (g_dir.back () == L'\\' || g_dir.back () == L'/')) g_dir.pop_back ();

  if (! g_proc || g_dir.empty () || ! create_pipe ())
    return false;

  g_changes.clear ();
  load_journal ();

  // SK frees plug-ins on shutdown; stay mapped while the worker may be running
  pin_module ((const void*)&worker);

  HANDLE thread = CreateThread (nullptr, 0, worker, nullptr, 0, nullptr);
  if (! thread)
  {
    CloseHandle (g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
    return false;
  }

  CloseHandle (thread);
  audit ("bridge started");
  return true;
}

// Called by SK when loaded through [Import.*]
extern "C" BOOL WINAPI SKPlugIn_Init (HMODULE hSpecialK)
{
#pragma comment(linker, "/EXPORT:" "SKPlugIn_Init" "=" __FUNCDNAME__)
  HANDLE claim = claim_process ();
  if (! claim)
    return FALSE;

  if (start (hSpecialK))
    return TRUE;

  CloseHandle (claim); // So that a later attempt is possible
  return FALSE;
}

// Called by the attacher on a remote thread. The argument is a buffer of 1024
// wchar_t that receives SK's config path.
extern "C" DWORD WINAPI SKCon_Attach (LPVOID out)
{
#pragma comment(linker, "/EXPORT:" "SKCon_Attach" "=" __FUNCDNAME__)
  HMODULE     sk;
  const DWORD found = find_special_k (&sk);

  if (found != ATTACH_OK)
    return found;

  HANDLE claim = claim_process ();
  if (! claim)
    return ATTACH_ALREADY;

  // SK does not know about us and will not call SKPlugIn_Shutdown, so it must
  // not be unmapped while the worker can still call into it.
  if (! pin_module (sk) || ! start (sk))
  {
    CloseHandle (claim); // So that a later attempt is possible
    return ATTACH_START_FAILED;
  }

  if (out)
    wcsncpy_s ((wchar_t*)out, 1024, g_dir.c_str (), _TRUNCATE);

  return ATTACH_OK;
}

// SK has already saved its config by now, so undoing here would not help: the journal
// stays on disk for the next time.
extern "C" BOOL WINAPI SKPlugIn_Shutdown (LPVOID)
{
#pragma comment(linker, "/EXPORT:" "SKPlugIn_Shutdown" "=" __FUNCDNAME__)
  InterlockedExchange (&g_stop, 1);

  // Let a running request finish. Bounded, because at process exit the worker
  // may already have been killed while holding the lock.
  for (int i = 0; i < 25; ++i)
  {
    if (TryAcquireSRWLockExclusive (&g_lock))
    {
      ReleaseSRWLockExclusive (&g_lock);
      break;
    }
    Sleep (10);
  }

  return TRUE;
}
