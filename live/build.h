// Special K's build: what it was made from, which of those files were edited since, and the tools that made it.
#pragma once

#include "writer.h"

#include "../common/json.hpp"

#include <array>
#include <atomic>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

using nlohmann::json;

struct Handle
{
  HANDLE h;
  explicit Handle (HANDLE handle) : h (handle) { }
  ~Handle () { if (h && h != INVALID_HANDLE_VALUE) CloseHandle (h); }
  Handle (const Handle&) = delete;
  operator HANDLE () const { return h; }
};

// Several can run at once, such as watch in a terminal and patch from sk-mcp
struct Lock
{
  Handle mutex;

  explicit Lock (const std::wstring& name) : mutex (CreateMutexW (nullptr, FALSE, (L"Local\\sk-live-" + name).c_str ()))
  {
    WaitForSingleObject (mutex, INFINITE);
  }
  ~Lock () { ReleaseMutex (mutex); }
};

inline double seconds ()
{
  static LARGE_INTEGER start, frequency;
  LARGE_INTEGER        now;
  if (! frequency.QuadPart) QueryPerformanceFrequency (&frequency), QueryPerformanceCounter (&start);
  QueryPerformanceCounter (&now);
  return double (now.QuadPart - start.QuadPart) / frequency.QuadPart;
}

inline json read_json (const fs::path& path)
{
  std::ifstream file (path, std::ios::binary);
  return file ? json::parse (file, nullptr, false) : json ();
}

inline void write_json (const fs::path& path, const json& content)
{
  const std::string text = content.dump (1);
  write_file (path, std::vector <uint8_t> (text.begin (), text.end ()));
}

inline std::string hex (std::string_view bytes)
{
  std::string out;
  for (const char c : bytes) out += std::format ("{:02x}", (uint8_t)c);
  return out;
}

// --- Programs ---

struct Cancelled : Refused { Cancelled () : Refused ("Cancelled") { } };

struct Result { DWORD code; std::string output; bool timed_out; };

// Runs a program without a window and waits for it. It gives way to the game, and ends if this program does.
inline Result run (const fs::path& exe, const std::wstring& arguments, const fs::path& folder, DWORD timeout_ms, const std::atomic <bool>* cancel = nullptr)
{
  static const HANDLE job = []
  {
    const HANDLE h = CreateJobObjectW (nullptr, nullptr);

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = { };
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limit.ProcessMemoryLimit               = (SIZE_T)8 << 30; // One wrong array size can take everything that the game needs
    SetInformationJobObject (h, JobObjectExtendedLimitInformation, &limit, sizeof (limit));
    return h;
  } ();

  SECURITY_ATTRIBUTES inherit = { sizeof (inherit), nullptr, TRUE };
  HANDLE              read, write;
  if (! CreatePipe (&read, &write, &inherit, 0)) refuse ("Cannot create a pipe");
  SetHandleInformation (read, HANDLE_FLAG_INHERIT, 0);

  Handle out (read);

  STARTUPINFOW start = { sizeof (start) };
  start.dwFlags    = STARTF_USESTDHANDLES;
  start.hStdInput  = GetStdHandle (STD_INPUT_HANDLE);
  start.hStdOutput = write;
  start.hStdError  = write;

  PROCESS_INFORMATION process = { };
  std::wstring        line    = L"\"" + exe.wstring () + L"\" " + arguments;

  const BOOL ok = CreateProcessW (exe.c_str (), line.data (), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                                    folder.c_str (), &start, &process);
  CloseHandle (write);
  if (! ok) refuse ("Cannot run %s (error %lu)", utf8 (exe).c_str (), GetLastError ());

  Handle p (process.hProcess), t (process.hThread);
  AssignProcessToJobObject (job, p);

  Result          result   = { };
  const ULONGLONG deadline = GetTickCount64 () + timeout_ms;

  for (;;)
  {
    const bool ended     = WaitForSingleObject (p, 20) == WAIT_OBJECT_0;
    DWORD      available = 0;

    while (PeekNamedPipe (out, nullptr, 0, nullptr, &available, nullptr) && available)
    {
      char  buffer [4096];
      DWORD got = 0;
      if (! ReadFile (out, buffer, min (available, (DWORD)sizeof (buffer)), &got, nullptr)) break;
      result.output.append (buffer, got);
    }

    if (ended) break;

    const bool cancelled = cancel && *cancel;
    if (cancelled || GetTickCount64 () > deadline)
    {
      result.timed_out = true;
      TerminateProcess    (p, 1);
      WaitForSingleObject (p, 5000);
      if (cancelled) throw Cancelled ();
      break;
    }
  }

  GetExitCodeProcess (p, &result.code);

  // The compiler and the linker write in the code page of consoles
  std::wstring text (result.output.size (), L'\0');
  text.resize (MultiByteToWideChar (CP_OEMCP, 0, result.output.data (), (int)result.output.size (), text.data (), (int)text.size ()));
  result.output = utf8 (text);
  return result;
}

// Calls it for 0 to count - 1, several at once. The first error stops the rest and is thrown here.
// check: called now and then, and can throw too
template <typename F, typename C> void in_parallel (size_t count, unsigned threads, std::atomic <bool>& cancel, C&& check, F&& each)
{
  std::atomic <size_t> next = 0, running = 0;
  std::mutex           lock;
  std::exception_ptr   error;

  const auto fail = [&]
  {
    const std::lock_guard <std::mutex> locked (lock);
    if (! error) error = std::current_exception ();
    cancel = true;
  };

  std::vector <std::thread> pool;
  for (unsigned i = 0; i < min ((size_t)threads, count); ++i)
  {
    ++running;
    pool.emplace_back ([&]
    {
      for (size_t n; ! cancel && (n = next++) < count; )
      {
        try         { each (n); }
        catch (...) { fail ();  }
      }
      --running;
    });
  }

  for (int i = 1; running; ++i)
  {
    Sleep (5);
    if (cancel || i % 50) continue;
    try         { check (); }
    catch (...) { fail ();  }
  }

  for (auto& thread : pool) thread.join ();
  if (error) std::rethrow_exception (error);
}

// --- What it was made from ---

struct Build
{
  bool     x86;
  fs::path checkout, objects, originals, work, image, map;

  // From any file in the checkout, the 64-bit one first
  static std::vector <Build> find (fs::path at)
  {
    for (at = fs::absolute (at); ; at = at.parent_path ())
    {
      const fs::path root = at / "build" / "LivePatch";

      std::vector <Build> found;
      for (const bool x86 : { false, true })
      {
        const wchar_t* const name     = x86 ? L"SpecialK32" : L"SpecialK64";
        const fs::path       platform = root / "obj" / (x86 ? "Win32" : "x64");

        // Older builds could not be patched if they were 32-bit
        if (fs::exists (root / "bin" / name += ".dll") && fs::exists (platform / "src"))
          found.push_back ({ x86, at, platform / "SpecialK", platform, platform / "patches", root / "bin" / name += ".dll", root / "bin" / name += ".map" });
      }
      if (! found.empty ()) return found;

      if (at == at.parent_path ())
        refuse ("No build that can be patched, run Special K's tools\\livepatch.bat first");
    }
  }

  const char* script () const { return x86 ? "tools\\livepatch.bat 32" : "tools\\livepatch.bat"; }
};

inline std::wstring lower_case (const std::wstring& text)
{
  std::wstring out (text.size (), L'\0');
  if (! text.empty ()) LCMapStringEx (LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.c_str (), (int)text.size (), out.data (), (int)out.size (), nullptr, nullptr, 0);
  return out;
}

inline bool has_extension (const fs::path& file, std::initializer_list <const wchar_t*> list)
{
  return std::ranges::any_of (list, [&](const wchar_t* extension) { return _wcsicmp (file.extension ().c_str (), extension) == 0; });
}

inline bool is_source (const fs::path& file) { return has_extension (file, { L".cpp" });                       }
inline bool is_header (const fs::path& file) { return has_extension (file, { L".h", L".hpp", L".inl", L".c" }); }

// One that is compiled into an object file of its own
struct Source
{
  std::wstring            name;                // Within the checkout, in lower case, as all names here
  fs::path                file, object;
  std::string             title, stem;         // Without its folder: every source file in the build has another name
  bool                    precompiled = false; // It uses the precompiled header
  std::set <std::wstring> headers;             // In src and include, also those in the precompiled header
  std::set <fs::path>     outside;             // Other ones in the checkout, which no copy was kept of
};

// What is known about the last time it was compiled, next to the object file that this made
struct Compiled
{
  fs::path                file;
  int64_t                 built;               // When the original object file was made
  std::string             key;
  std::string             code;                // The same, whatever the comments in the headers say
  bool                    unchanged = false;   // It is the same as the original one
  std::set <std::wstring> includes;            // Files in src and include

  Compiled (const Build& build, const Source& source) :
    file (build.work / from_utf8 (source.stem + ".json")), built (fs::last_write_time (source.object).time_since_epoch ().count ())
  {
    const json content = read_json (file);
    if (! content.is_object () || content.value ("built", 0ll) != built) return;

    key       = content.value ("key", "");
    code      = content.value ("code", "");
    unchanged = content.value ("unchanged", false);
    for (const auto& name : content ["includes"]) includes.insert (from_utf8 (name.get <std::string> ()).wstring ());
  }

  void write () const
  {
    json names = json::array ();
    for (const auto& name : includes) names.push_back (utf8 (name));
    write_json (file, { { "built", built }, { "key", key }, { "code", code }, { "unchanged", unchanged }, { "includes", names } });
  }
};

class Sources
{
public:
  struct Edited
  {
    fs::path                  now, original;   // Empty if there is none
    std::string               sha256;
    fs::file_time_type        written = { };
    std::vector <uint8_t> text () const { return now.empty () ? std::vector <uint8_t> () : read_file (now); }
  };

  const Build&                       build;
  std::map <std::wstring, Source>    all;
  Source                             stdafx;
  std::map <std::wstring, Edited>    edited;   // Those that are not as they were built

  // named: what was just saved. Of the others, those with the same size and time count as the same.
  explicit Sources (const Build& build, const std::set <fs::path>& named = { }) : build (build)
  {
    fs::create_directories (build.work);
    read_log ();

    std::set <std::wstring> asked;
    for (const auto& file : named) asked.insert (name_of (file));

    for (const wchar_t* folder : { L"src", L"include" })
    {
      std::map <std::wstring, fs::path> now = files_in (build.checkout, folder), originals = files_in (build.originals, folder);

      for (const auto& [name, path] : now)
      {
        // As it is written there
        if (const auto source = all.find (name); source != all.end ())
        {
          source->second.file  = path;
          source->second.title = utf8 (path.filename ());
        }

        const auto original = originals.find (name);
        if (original == originals.end ())
        {
          if (is_header (path)) add (name, path, { });
          continue;
        }

        if (! known.contains (name)) continue;

        const bool same_size = fs::file_size (path) == fs::file_size (original->second);
        if (same_size && ! asked.contains (name) && fs::last_write_time (path) == fs::last_write_time (original->second)) continue;
        if (same_size && read_file (path) == read_file (original->second)) continue;
        add (name, path, original->second);
      }

      for (const auto& [name, path] : originals)
        if (known.contains (name) && ! now.contains (name)) add (name, { }, path);
    }
  }

  std::wstring name_of (const fs::path& file) const { return lower_case (fs::relative (file, build.checkout).wstring ()); }

  // The headers that a source file uses and that were edited
  std::map <std::string, std::string> edited_headers (const Source& source) const
  {
    std::map <std::string, std::string> out;
    for (const auto& [name, file] : edited)
      if (source.headers.contains (name)) out [utf8 (name)] = hex (file.sha256);
    return out;
  }

  // Tells apart every version of a source file and its headers. Empty if all are as they were built.
  // With checksums of the headers' code instead, comments in them make no difference
  std::string key (const Source& source, const std::map <std::string, std::string>& code = { }) const
  {
    std::string text;
    if (const auto it = edited.find (source.name); it != edited.end ()) text = "source " + hex (it->second.sha256) + "\n";
    for (const auto& [name, checksum] : edited_headers (source)) text += name + " " + (code.contains (name) ? code.at (name) : checksum) + "\n";
    return text.empty () ? "" : hex (sha256 (std::vector <uint8_t> (text.begin (), text.end ())));
  }

  const Source* find (const fs::path& file) const
  {
    const auto it = all.find (name_of (file));
    return it != all.end () ? &it->second : nullptr;
  }

  // Those that use a header
  std::vector <const Source*> users (const fs::path& header) const
  {
    std::vector <const Source*> out;
    const std::wstring          name = name_of (header);
    for (const auto& [_, source] : all) if (source.headers.contains (name)) out.push_back (&source);
    return out;
  }

  // Saved again, while it was being compiled
  void check_unchanged () const
  {
    for (const auto& [name, file] : edited)
    {
      std::error_code ec;
      if (! file.now.empty () && fs::last_write_time (file.now, ec) != file.written)
        refuse ("%s changed while it was being compiled, try again", utf8 (file.now.filename ()).c_str ());
    }
  }

private:
  std::set <std::wstring> known;               // Everything that went into the build

  void add (const std::wstring& name, const fs::path& now, const fs::path& original)
  {
    // Editors replace files, and then there is none for a moment
    Edited file = { now, original };
    if (! now.empty ()) file.written = fs::last_write_time (now), file.sha256 = sha256 (read_file (now));
    edited [name] = std::move (file);
  }

  static std::map <std::wstring, fs::path> files_in (const fs::path& root, const wchar_t* folder)
  {
    std::map <std::wstring, fs::path> out;
    const size_t                      start = (root / "").wstring ().size ();
    for (const auto& entry : fs::recursive_directory_iterator (root / folder))
      if (entry.is_regular_file ()) out [lower_case (entry.path ().wstring ().substr (start))] = entry.path ();
    return out;
  }

  // MSBuild writes down which files the compiler read for each source file
  void read_log ()
  {
    const auto         bytes = read_file (build.objects / "SpecialK.tlog" / "CL.read.1.tlog");
    const std::wstring text  = lower_case (std::wstring ((const wchar_t*)bytes.data (), bytes.size () / 2)),
                       root  = lower_case ((build.checkout / "").wstring ());
    Source*            source = nullptr, ignored;

    const auto each_line = [&](auto&& f)
    {
      for (size_t at = 0; at < text.size (); )
      {
        const size_t      end  = min (text.find (L'\n', at), text.size ());
        std::wstring_view line = std::wstring_view (text).substr (at, end - at);
        at = end + 1;

        while (! line.empty () && line.back () == L'\r') line.remove_suffix (1);
        if (! line.empty () && line [0] == 0xFEFF)       line.remove_prefix (1);
        if (! line.empty ()) f (line);
      }
    };

    each_line ([&](std::wstring_view line)
    {
      const bool start = line [0] == L'^';
      if (start) line.remove_prefix (1), source = &ignored;

      if (! line.starts_with (root)) return;
      const std::wstring name (line.substr (root.size ()));

      if (start)
      {
        const fs::path path   = build.checkout / name;
        const fs::path object = build.objects / (path.stem ().wstring () + L".obj");
        if (! name.starts_with (L"src\\") || ! is_source (path) || ! fs::exists (object)) return;

        source  = name == L"src\\stdafx.cpp" ? &stdafx : &all [name];
        *source = { name, path, object, utf8 (path.filename ()), utf8 (path.stem ()) };
        known.insert (name);
      }
      else if (! source || source == &ignored) return;
      else if (name.starts_with (L"src\\") || name.starts_with (L"include\\"))
      {
        source->headers.insert (name);
        known.insert (name);
      }
      else if (name.ends_with (L".pch"))        source->precompiled = true;
      else if (! name.starts_with (L"build\\")) source->outside.insert (build.checkout / name);
    });

    for (auto& [name, s] : all)
    {
      // It may use other ones by now
      for (const auto& other : Compiled (build, s).includes) s.headers.insert (other), known.insert (other);

      s.headers.erase (name);
      if (s.precompiled) s.headers.insert (stdafx.headers.begin (), stdafx.headers.end ());
    }
  }
};

// Another version of any of these needs a new build, because there is nothing to compare it with
inline void check_outside (const Source& source, const DebugInfo& debug)
{
  std::string changed;
  const auto  built = fs::last_write_time (source.object);

  for (const fs::path& file : source.outside)
  {
    std::error_code ec;
    if (const auto written = fs::last_write_time (file, ec); ! ec && written <= built) continue;

    // Another branch and back gives it another time, but not other content
    const std::string name = utf8 (file);
    const auto        it   = std::ranges::find_if (debug.files, [&](const Checksum& f) { return _stricmp (f.file.c_str (), name.c_str ()) == 0 && ! f.sha256.empty (); });
    if (ec || it == debug.files.end () || sha256 (read_file (file)) != it->sha256) changed += "\n  " + name;
  }

  if (! changed.empty ()) refuse ("Changes outside of src and include need a new build:%s", changed.c_str ());
}

// --- The compiler and the linker ---

// Of the same Windows SDK as the headers that were used
inline fs::path windows_libraries (const DebugInfo& debug, bool x86)
{
  const std::string& arguments = debug.build.arguments;
  const std::string  headers   = "\\Windows Kits\\10\\Include\\";
  const size_t       at        = arguments.find (headers);
  if (at == std::string::npos) refuse ("Cannot find the Windows SDK");

  const size_t start = arguments.rfind (':', at) - 1, version = at + headers.size ();

  return from_utf8 (arguments.substr (start, at - start)) / "Windows Kits" / "10" / "Lib" /
         from_utf8 (arguments.substr (version, arguments.find ('\\', version) - version)) / "um" / (x86 ? "x86" : "x64");
}

// The compiler wrote its include paths from the environment down as options, at the end. As options they give
// warnings that they don't give in the environment, so they go back there. It also warns about two precompiled headers.
inline std::string restore_environment (const std::string& arguments, bool other_pch)
{
  std::vector <std::string> words;
  bool                      quoted = false, inside = false;

  for (const char c : arguments)
  {
    if (c == '"') quoted = ! quoted;
    if (c == ' ' && ! quoted) { inside = false; continue; }
    if (! inside) words.emplace_back ();
    inside = true;
    words.back () += c;
  }

  const auto take = [&](const std::string& option)
  {
    std::string paths;
    for (; ! words.empty () && words.back ().starts_with (option); words.pop_back ())
    {
      std::string path = words.back ().substr (option.size ());
      std::erase (path, '"');
      paths = path + (paths.empty () ? "" : ";") + paths;
    }
    return from_utf8 (paths).wstring ();
  };

  if (! words.empty () && words.back () == "-X")
  {
    words.pop_back ();
    SetEnvironmentVariableW (L"EXTERNAL_INCLUDE", take ("-external:I").c_str ());
    SetEnvironmentVariableW (L"INCLUDE",          take ("-I")         .c_str ());
  }

  std::string rest;
  for (const auto& word : words)
    if (! other_pch || ! (word.starts_with ("-Fp") || word.starts_with ("\"-Fp"))) rest += word + " ";
  return rest;
}

// Exactly as before: the path of the source is part of the code, through __FILE__
inline void compile (const Build& build, const DebugInfo& debug, const std::string& stem, const fs::path& object, const std::string& more, const std::atomic <bool>& cancel)
{
  const fs::path compiler = from_utf8 (debug.build.compiler),
                 response = build.work / from_utf8 (stem + ".rsp");
  {
    static std::mutex                  lock;
    const std::lock_guard <std::mutex> locked (lock);

    std::ofstream out (response, std::ios::binary);
    out << "\xEF\xBB\xBF" << restore_environment (debug.build.arguments, more.find ("-Fp") != std::string::npos) << " " << more << " -Fo\"" << utf8 (object) << "\" \"" << debug.build.source << "\"";
  }

  const Result compiled = run (compiler, L"@\"" + response.wstring () + L"\"", from_utf8 (debug.build.folder), 600'000, &cancel);
  if (compiled.timed_out) refuse ("The compiler did not finish");
  if (compiled.code)
  {
    // It starts with the name of the file
    const std::string name  = utf8 (debug.source ().filename ());
    const size_t      start = compiled.output.starts_with (name) ? min (compiled.output.find ('\n') + 1, compiled.output.size ()) : 0;
    refuse ("%s does not compile:\n%s", name.c_str (), compiled.output.c_str () + start);
  }
}
