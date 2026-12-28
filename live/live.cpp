// Replaces functions of a running Special K with edited ones, without restarting the game.
//
//   sk-live check  <all|file>        What would change
//   sk-live patch  <file>            Change it. After a change to a header, that is every file that uses it
//   sk-live watch  [folder]          Change it on every save
//   sk-live undo   [all|<file.cpp>]  Take back the last patch, all of them, or those of one file
//   sk-live redo   [<file.cpp>]      Use what was taken back again
//   sk-live status                   Games that can be patched
//
// Needs Special K built with its tools\livepatch.bat. See docs/live.md.

#include "affected.h"

#include <future>

#pragma comment (lib, "ole32.lib")

// --- Games ---

struct Session
{
  fs::path folder;
  json     info;

  DWORD       pid     () const { return info ["pid"];                                                     }
  uint64_t    started () const { return info ["started"];                                                 }
  std::string exe     () const { return utf8 (from_utf8 (info ["exe"].get <std::string> ()).filename ()); }

  bool runs (const Image& image) const
  {
    wchar_t guid [40] = { };
    StringFromGUID2 (image.pdb_guid, guid, 40);

    return info.value ("timestamp", 0u) == image.timestamp && info.value ("image_size", 0u) == image.size && info.value ("pdb_guid", "") == utf8 (guid);
  }

  // The number of the patch that a source file runs with, 0 for the original code
  uint32_t used (const std::string& source) const
  {
    for (const auto& p : info ["patches"])
      if (p.value ("used", false) && _stricmp (p.value ("source", "").c_str (), source.c_str ()) == 0) return p.value ("sequence", 0u);
    return 0;
  }

  // Once nothing else can change it
  void update ()
  {
    for (int i = 0; i < 100; ++i, Sleep (10))
      if (json now = read_json (folder / "session.json"); now.is_object ()) { info = std::move (now); return; }
    refuse ("%s has ended", exe ().c_str ());
  }
};

static std::vector <Session> find_sessions ()
{
  std::vector <Session> sessions;
  std::error_code       ec;

  for (const auto& entry : fs::directory_iterator (fs::temp_directory_path () / "SK" / "LivePatch", ec))
  {
    const std::wstring name = entry.path ().filename ();
    const DWORD        pid  = wcstoul (name.c_str (), nullptr, 10);
    if (std::to_wstring (pid) != name) continue;

    Session session = { entry.path (), read_json (entry.path () / "session.json") };

    // Process IDs are used again, so the start time has to match too
    bool   running = false;
    Handle process (OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
    if (process && WaitForSingleObject (process, 0) == WAIT_TIMEOUT)
    {
      FILETIME created, exited, kernel, user;
      GetProcessTimes (process, &created, &exited, &kernel, &user);

      // Special K may not have written the file yet
      running = ! session.info.is_object () ||
                  session.info.value ("started", 0ull) == ((uint64_t)created.dwHighDateTime << 32 | created.dwLowDateTime);
    }

    if (! running)
      fs::remove_all (entry.path (), ec); // Patches of a game that has ended
    else if (session.info.is_object ())
      sessions.push_back (std::move (session));
  }
  return sessions;
}

static Session choose_session (std::vector <Session> sessions, DWORD pid)
{
  if (pid)
    std::erase_if (sessions, [&](const Session& s) { return s.pid () != pid; });

  if (sessions.empty ())
    refuse ("No game is running with a Special K that can be patched");

  if (sessions.size () > 1)
  {
    std::string list;
    for (const auto& s : sessions) list += "\n  --pid " + std::to_string (s.pid ()) + "  " + s.exe ();
    refuse ("More than one game is running, choose one:%s", list.c_str ());
  }
  return sessions.front ();
}

// Waits until Special K has done it
static json request (const Session& session, json what)
{
  Lock lock (std::to_wstring (session.pid ()));

  const fs::path result = session.folder / "result.json", temp = session.folder / "request.tmp";

  LARGE_INTEGER now;
  QueryPerformanceCounter (&now);
  what ["id"] = (uint64_t)now.QuadPart;

  std::error_code ec;
  fs::remove (result, ec);

  std::ofstream (temp, std::ios::binary) << what.dump ();
  fs::rename    (temp, session.folder / "request.json");

  Handle process (OpenProcess (SYNCHRONIZE, FALSE, session.pid ()));

  for (int i = 0; i < 1500; ++i)
  {
    if (fs::exists (result, ec))
    {
      const json answer = read_json (result);
      if (answer.is_object () && answer.value ("id", 0ull) == what ["id"].get <uint64_t> ())
        return answer;
    }
    if (process && WaitForSingleObject (process, 10) == WAIT_OBJECT_0)
      refuse ("The game ended");
  }
  refuse ("Special K did not answer");
}

// --- Earlier patches ---

// Next to each patch: what is in it for each source file, by its title
using Record = std::map <std::string, EarlierPatch>;

static fs::path record_path (const Session& session, uint32_t sequence) { return session.folder / ("patch_" + std::to_string (sequence) + ".json"); }
static fs::path text_path   (const Session& session, uint32_t sequence, const std::string& source)
{
  return session.folder / from_utf8 (source + "_" + std::to_string (sequence) + ".txt");
}

static void write_record (const Session& session, uint32_t sequence, const Record& record)
{
  json files = json::object ();
  for (const auto& [source, patch] : record)
  {
    json variables = json::array (), added = json::array ();
    for (const auto& v : patch.variables)
      variables.push_back ({ { "name", v.name }, { "type",  v.type  }, { "value", v.value }, { "lines", v.lines }, { "order", v.order },
                             { "flag", v.flag }, { "patch", v.patch }, { "rva",   v.rva   }, { "external", v.external } });
    for (const auto& f : patch.functions)
      added.push_back ({ { "name", f.name }, { "patch", f.patch }, { "rva", f.rva } });

    files [source] = { { "key", patch.key }, { "headers", patch.headers }, { "variables", variables }, { "functions", added } };
    write_file (text_path (session, sequence, source), patch.text);
  }
  write_json (record_path (session, sequence), files);
}

// Of the running game, the first one first. Undone ones count too: their variables are still there.
static std::map <uint32_t, Record> read_records (const Session& session)
{
  static std::map <std::pair <uint64_t, uint32_t>, Record> known; // They never change

  std::map <uint32_t, Record> out;
  for (const auto& p : session.info ["patches"])
  {
    const uint32_t sequence = p.value ("sequence", 0u);
    if (out.contains (sequence)) continue;

    Record& record = known [{ session.started (), sequence }];
    if (record.empty ())
    {
      const fs::path path    = record_path (session, sequence);
      const json     content = read_json (path);
      if (! content.is_object ()) refuse ("%s is missing, start the game again", utf8 (path).c_str ());

      for (const auto& [source, file] : content.items ())
      {
        EarlierPatch& patch = record [source];
        patch = { sequence, file ["key"], file ["headers"] };

        for (const auto& v : file ["variables"])
          patch.variables.push_back ({ v ["name"], v ["type"], v ["value"], v ["lines"], v ["order"], v ["flag"], v ["patch"], v ["rva"], v ["external"] });
        for (const auto& f : file ["functions"])
          patch.functions.push_back ({ f ["name"], f ["patch"], f ["rva"] });
        patch.text = read_file (text_path (session, sequence, source));
      }
    }
    out [sequence] = record;
  }
  return out;
}

static void undo_or_redo (const Session& session, const json& what)
{
  const json answer = request (session, what);
  if (! answer.value ("ok", false)) refuse ("%s", answer.value ("message", "").c_str ());
  printf ("%s\n", answer.value ("message", "").c_str ());
}

// --- Patching ---

struct Options
{
  bool  apply     = false;
  bool  new_state = false;
  bool  x86       = false; // For a check. Otherwise it depends on the game
  bool  all       = false; // Check every file, also those that are as they were built
  bool  full      = false; // Compile every file that uses an edited header, also those that the edit doesn't seem to reach
  DWORD pid       = 0;
};

// Something is missing that another file may have, once that was saved too
struct Unresolved : Refused { using Refused::Refused; };

// What it takes to compile and compare one file. Everything else refers to what is in here.
struct Unit
{
  const Source*              source;
  std::string                key, code;
  std::vector <EarlierPatch> earlier;          // The last one first
  bool                       complete = false; // Without any shortcut

  fs::path                    object;
  std::unique_ptr <Object>    original, edited;
  std::unique_ptr <DebugInfo> original_debug, edited_debug;
  Listing                     original_listing, edited_listing;
  std::unique_ptr <Builder>   builder;
  std::optional <Compiled>    compiled;
  double                      compile_time = 0, compare_time = 0;

  explicit Unit (const Source& source) : source (&source) { }

  // It does what the original does
  bool same () const { return ! builder || (builder->changed.empty () && ! builder->adds_shared ()); }

  void forget () { builder.reset (); original.reset (); edited.reset (); original_debug.reset (); edited_debug.reset (); }
};

// The precompiled header that most files use, which has to be made again if any of the headers in it changed
struct Precompiled
{
  fs::path                object;           // With its types
  std::string             options;          // To use it
  std::unique_ptr <Object> original_object, edited_object;
  std::unique_ptr <Types>  before, now;

  const Types* edited () const { return now ? now.get () : before.get (); }

  Precompiled (const Build& build, const Sources& sources, const std::map <std::string, std::string>& codes)
  {
    const Source& stdafx = sources.stdafx;
    object = stdafx.object;

    original_object = std::make_unique <Object> (object);
    const Object& original = *original_object;
    before = std::make_unique <Types> (original);

    const std::string key = sources.key (stdafx);
    if (key.empty ()) return;

    const DebugInfo debug (original);
    check_outside  (stdafx, debug);

    const fs::path pch = build.work / "stdafx.pch";
    object  = build.work / "stdafx.new.obj";
    options = "-Fp\"" + utf8 (pch) + "\"";

    Compiled compiled (build, stdafx);
    if (compiled.key != key || ! fs::exists (object) || ! fs::exists (pch))
    {
      std::string names;
      for (const auto& [name, checksum] : sources.edited_headers (stdafx)) names += (names.empty () ? "" : ", ") + utf8 (from_utf8 (name).filename ());
      printf ("Most files use %s, through the precompiled header, which has to be made again first.\n", names.c_str ());
      fflush (stdout);

      compiled.key = "";
      compiled.write ();

      const double             start  = seconds ();
      const std::atomic <bool> cancel = false;
      compile (build, debug, stdafx.stem, object, options, cancel);
      sources.check_unchanged ();

      compiled.key  = key;
      compiled.code = sources.key (stdafx, codes);
      compiled.write ();
      printf ("Made in %.1f s.\n", seconds () - start);
      fflush (stdout);
    }

    now = std::make_unique <Types> (*(edited_object = std::make_unique <Object> (object)));

    // What uses them would be refused too, but only once a lot was compiled
    std::vector <std::string> warnings;
    const auto                changed = Types::compare_precompiled (*before, *now, warnings);
    std::string               list;

    for (const auto& warning : warnings) printf ("Warning: %s\n", warning.c_str ());
    for (const auto& type : changed) list += "\n  " + type;
    if (! list.empty ()) refuse ("The members of these changed, which needs a new build:%s", list.c_str ());
  }
};

static void compile_and_compare (Unit& unit, const Build& build, const Sources& sources, const Precompiled& precompiled, const Image& image,
                                 const std::shared_future <std::shared_ptr <Map>>& addresses, const std::map <std::string, Builder::Place, std::less <>>& shared, const Options& options, const std::atomic <bool>& cancel)
{
  const Source& source = *unit.source;

  unit.original       = std::make_unique <Object>    (source.object);
  unit.original_debug = std::make_unique <DebugInfo> (*unit.original);
  const DebugInfo& original_debug = *unit.original_debug;

  std::error_code ec;
  if (! fs::equivalent (original_debug.source (), source.file, ec))
    refuse ("%s was made from %s", utf8 (source.object).c_str (), utf8 (original_debug.source ()).c_str ());

  check_outside (source, original_debug);

  // Everything as it was when Special K was built
  const std::string root = utf8 (build.checkout / "");
  for (const Checksum& f : original_debug.files)
  {
    if (f.sha256.empty () || _strnicmp (f.file.c_str (), root.c_str (), root.size ()) != 0) continue;

    const std::wstring name = lower_case (from_utf8 (f.file.substr (root.size ())).wstring ());
    if (name != source.name && ! source.headers.contains (name)) continue;

    const fs::path original = build.originals / name;
    if (! fs::exists (original) || sha256 (read_file (original)) != f.sha256)
      refuse ("%s is not what Special K was built from, run %s again", utf8 (original).c_str (), build.script ());
  }

  // --- Compile ---

  unit.object = build.work / from_utf8 (source.stem + ".new.obj");
  unit.compiled.emplace (build, source);

  if (unit.compiled->key != unit.key || unit.complete || ! fs::exists (unit.object))
  {
    const double   start        = seconds ();
    const fs::path dependencies = build.work / from_utf8 (source.stem + ".includes.json");

    // An object file that is not finished has no key
    unit.compiled->key = "";
    unit.compiled->unchanged = false;
    unit.compiled->write ();

    compile (build, original_debug, source.stem, unit.object, "-sourceDependencies \"" + utf8 (dependencies) + "\"" + (source.precompiled ? " " + precompiled.options : ""), cancel);

    unit.compiled->includes.clear ();
    const json read = read_json (dependencies);
    if (! read.is_object ()) refuse ("Cannot read %s", utf8 (dependencies).c_str ());
    for (const auto& file : read ["Data"] ["Includes"])
    {
      const std::string path = file.get <std::string> ();
      if (_strnicmp (path.c_str (), root.c_str (), root.size ()) != 0) continue;

      const std::wstring name = lower_case (from_utf8 (path.substr (root.size ())).wstring ());
      if (name.starts_with (L"src\\") || name.starts_with (L"include\\")) unit.compiled->includes.insert (name);
    }
    fs::remove (dependencies, ec);

    unit.compile_time = seconds () - start;
  }

  // --- Compare ---

  const double start = seconds ();

  unit.edited       = std::make_unique <Object>    (unit.object);
  unit.edited_debug = std::make_unique <DebugInfo> (*unit.edited);

  const auto now = [&](const std::wstring& name) -> const Sources::Edited*
  {
    const auto it = sources.edited.find (name);
    return it != sources.edited.end () ? &it->second : nullptr;
  };

  std::set <std::wstring> used = source.headers;
  used.insert (unit.compiled->includes.begin (), unit.compiled->includes.end ());
  used.erase  (source.name);

  for (const Checksum& f : unit.edited_debug->files)
  {
    if (f.sha256.empty () || _strnicmp (f.file.c_str (), root.c_str (), root.size ()) != 0) continue;

    const Sources::Edited* file = now (lower_case (from_utf8 (f.file.substr (root.size ())).wstring ()));
    if (file && f.sha256 != file->sha256)
      refuse ("%s changed while it was being compiled, try again", utf8 (file->now.filename ()).c_str ());
  }

  if (! unit.complete && Builder::same_code (*unit.original, *unit.edited))
  {
    unit.compiled->key       = unit.key;
    unit.compiled->code      = unit.code;
    unit.compiled->unchanged = true;
    unit.forget ();
    return;
  }
  unit.compiled->key  = unit.key;
  unit.compiled->code = unit.code;

  const std::string              path   = utf8 (source.file);
  const Sources::Edited*         edited = now (source.name);
  const auto                     text   = read_file (build.originals / source.name);

  unit.original_listing.add (path, text);
  unit.edited_listing  .add (path, edited ? edited->text () : text);

  for (const auto& name : used)
  {
    const Sources::Edited* header = now (name);
    if (! header) continue;

    const std::string header_path = utf8 (build.checkout / name);
    unit.original_listing.add (header_path, header->original.empty () ? std::vector <uint8_t> () : read_file (header->original));
    unit.edited_listing  .add (header_path, header->text ());
  }

  unit.original_debug->read_lines (*unit.original, unit.original_listing);
  unit.edited_debug  ->read_lines (*unit.edited,   unit.edited_listing);

  const Types* before = source.precompiled ? precompiled.before.get () : nullptr;
  const Types* after  = source.precompiled ? precompiled.edited ()     : nullptr;

  unit.builder = std::make_unique <Builder> (Version { *unit.original, *unit.original_debug, unit.original_listing, before },
                                             Version { *unit.edited,   *unit.edited_debug,   unit.edited_listing,   after  },
                                             image, *addresses.get (), addresses.get ()->own (ansi (source.object.filename ())));
  unit.builder->shared = shared;
  unit.builder->compare (unit.earlier, options.new_state);

  unit.compare_time = seconds () - start;
}

// Each file only knows its own past. A variable that several of them have is still one variable.
static void agree_on_variables (std::vector <std::unique_ptr <Unit>>& units, const std::map <uint32_t, Record>& records)
{
  struct Known { std::optional <Builder::Place> place; std::string type; const Unit* from; };
  std::map <std::string, Known> known;

  for (const auto& unit : units)
  {
    for (const auto& v : unit->builder->shared_variables ())
    {
      if (! v.certain || ! v.place) continue;

      const auto [it, inserted] = known.emplace (v.name, Known { v.place, v.type, unit.get () });
      if (! inserted && (it->second.place->module != v.place->module || it->second.place->rva != v.place->rva))
        refuse ("%s and %s have another %s, please report this", it->second.from->source->title.c_str (), unit->source->title.c_str (), readable (v.name).c_str ());
    }
  }

  // Added by a patch of a file that is not in this one
  for (auto record = records.rbegin (); record != records.rend (); ++record)
    for (const auto& [_, patch] : record->second)
      for (const auto& v : patch.variables)
        if (v.external) known.emplace (v.name, Known { Builder::Place { v.patch, v.rva }, v.type, nullptr });

  for (const auto& unit : units)
  {
    for (const auto& v : unit->builder->shared_variables ())
    {
      const auto it = known.find (std::string (v.name));
      if (v.certain || it == known.end () || ! Builder::same_type (it->second.type, v.type)) continue;
      if (v.place && v.place->module == it->second.place->module && v.place->rva == it->second.place->rva) continue;
      unit->builder->place_variable (v.name, *it->second.place);
    }
  }
}

static void print_changes (const Unit& unit, bool alone)
{
  const Builder&     b      = *unit.builder;
  const size_t       most   = alone ? 25 : 5;
  const char* const  indent = alone ? "" : "  ";

  const auto list = [&](const char* title, const std::vector <std::string_view>& names)
  {
    if (names.empty ()) return;
    printf ("%s%s:\n", indent, title);
    for (size_t i = 0; i < names.size () && i < most; ++i) printf ("%s  %s\n", indent, readable (names [i]).c_str ());
    if (names.size () > most) printf ("%s  and %zu more\n", indent, names.size () - most);
  };

  std::vector <std::string_view> new_variables, kept_variables;
  for (const auto& v : b.variables)
    if (v.name.find ("$TSS") == std::string::npos) (v.patch ? kept_variables : new_variables).push_back (v.name);

  if (! alone) printf ("%s\n", unit.source->title.c_str ());
  list ("Changed", b.changed);
  list ("New",     b.added);
  list ("New variables", new_variables);
  list ("Variables that an earlier patch added, with their current values", kept_variables);
  if (b.matched) printf ("%s%zu local variables and functions got another name and were matched by line.\n", indent, b.matched);
  for (const auto& warning : b.warnings) printf ("%sWarning: %s\n", indent, warning.c_str ());
}

// Makes the DLL and its map file
static void link_patch (const Build& build, const Image& image, const Precompiled& precompiled, const DebugInfo& debug, std::vector <PatchWriter::Unit>& parts,
                        const std::string& title, uint32_t sequence, uint64_t base, const fs::path& dll, const fs::path& map)
{
  const fs::path tables_obj = build.work / "tables.obj",
                 types_obj  = build.work / "types.obj",
                 response   = build.work / "link.rsp";

  PatchWriter writer (parts, image);
  writer.write    (tables_obj, title, sequence);
  write_pch_types (Object (precompiled.object), types_obj);

  {
    std::ofstream out (response, std::ios::binary);
    out << "\xEF\xBB\xBF"
           "/nologo /dll /debug /opt:ref /opt:noicf /incremental:no /noentry /nodefaultlib /noimplib /noexp /ignore:4099,4210,4197 "
           "/export:SKLivePatch,DATA /map:\"" << utf8 (map) << "\" /base:0x" << std::format ("{:X}", base) <<
           // Only x64 code has to be near what it refers to. x86 exception handlers are not in a table, like those of a DLL without one
           (build.x86 ? " /machine:x86 /safeseh:no" : " /machine:x64 /dynamicbase:no /highentropyva:no") <<
           " /libpath:\"" << utf8 (windows_libraries (debug, build.x86)) << "\" /out:\"" << utf8 (dll) << "\" \"" << utf8 (tables_obj) << "\" \"" << utf8 (types_obj) << "\"";
    for (const auto& part : parts) out << " \"" << utf8 (part.object) << "\"";
    out << " kernel32.lib user32.lib gdi32.lib advapi32.lib shell32.lib ole32.lib oleaut32.lib shlwapi.lib";
  }

  const Result linked = run (from_utf8 (debug.build.compiler).parent_path () / "link.exe", L"@\"" + response.wstring () + L"\"", build.work, 120'000);
  if (linked.timed_out) refuse ("The linker did not finish");
  if (linked.code)
  {
    // "... unresolved external symbol "int __cdecl f(int)" (?f@@YAHH@Z) referenced in ..."
    const std::string      before = "unresolved external symbol ";
    std::set <std::string> missing;
    for (size_t at = 0; (at = linked.output.find (before, at)) != std::string::npos; )
    {
      at += before.size ();
      const bool   quoted = linked.output [at] == '"';
      const size_t start  = at + quoted, end = linked.output.find_first_of (quoted ? "\"\r\n" : " \r\n", start);
      missing.insert (linked.output.substr (start, end - start));
    }
    if (missing.empty ()) refuse ("It cannot be linked:\n%s", linked.output.c_str ());

    std::string list;
    for (const auto& name : missing) list += "\n  " + name;
    throw Unresolved ("It uses something that is in none of the files:" + list);
  }
}

// What later patches have to know about this one. The first unit is the first part of the patch, and so on
static Record make_record (const std::vector <std::unique_ptr <Unit>>& units, const Sources& sources, uint32_t sequence, const Map& addresses)
{
  Record record;

  for (size_t u = 0; u < units.size (); ++u)
  {
    const Unit& unit = *units [u];
    const auto& b    = *unit.builder;
    auto&       out  = record [unit.source->title];

    out.sequence = sequence;
    out.key      = unit.code;
    out.headers  = sources.edited_headers (*unit.source);
    out.text     = unit.edited_listing.text;

    // What the linker left out is not there for later ones either
    for (size_t i = 0; i < b.variables.size (); ++i)
    {
      AddedVariable v = b.variables [i];
      if (! v.patch)
      {
        const auto rva = PatchWriter::address (addresses, v.name, v.external, u, i);
        if (! rva) continue;
        v.patch = sequence;
        v.rva   = *rva;
      }
      out.variables.push_back (v);
    }

    for (const auto name : b.added)
    {
      if (! b.defined (name)->external () || b.edited.section (*b.defined (name))->shared ()) continue;

      const auto home = b.shared.find (name);
      if (home != b.shared.end ()) out.functions.push_back ({ std::string (name), home->second.module, home->second.rva });
      else if (const auto rva = PatchWriter::address (addresses, std::string (name), true, u, 0)) out.functions.push_back ({ std::string (name), sequence, *rva });
    }
  }
  return record;
}

// Makes the game run like the source, for the files that were named and all that use a header that was edited: all of them, or none.
static void update (const std::vector <fs::path>& named, const Options& options)
{
  std::string title;
  for (const auto& file : named)
  {
    if (! fs::exists (file) && ! is_header (file) && ! options.all) refuse ("%s does not exist", utf8 (file).c_str ());
    if (title.empty ()) title = utf8 (file.filename ());
  }
  if (named.size () > 1) title += " and " + std::to_string (named.size () - 1) + " more";

  const auto builds = Build::find (named.front ().parent_path ());

  std::optional <Session> session;
  std::optional <Lock>    game;
  std::optional <Image>   image;
  const Build*            build = &builds.front ();

  if (options.apply)
  {
    // Games with another build only matter if there is no other
    std::vector <std::unique_ptr <Image>> images;
    for (const Build& b : builds) images.push_back (std::make_unique <Image> (b.image));

    const auto runs     = [&](const Session& s) { return std::ranges::any_of (images, [&](const auto& i) { return s.runs (*i); }); };
    auto       sessions = find_sessions ();
    if (std::ranges::any_of (sessions, runs))
      std::erase_if (sessions, [&](const Session& s) { return ! runs (s) && s.pid () != options.pid; });

    session = choose_session (std::move (sessions), options.pid);
    game.emplace (std::to_wstring (session->pid ()));
    session->update ();

    if (session->info.value ("format", 0u) != patch::Header::Version)
      refuse ("sk-live and Special K use different patch formats, update both");
    if (! runs (*session))
      refuse ("%s runs another build of Special K than the one in %s", session->exe ().c_str (), utf8 (build->image.parent_path ().parent_path ()).c_str ());

    for (size_t i = 0; i < builds.size (); ++i)
      if (session->runs (*images [i])) build = &builds [i], image = std::move (*images [i]);

    if (! build->x86 && session->info.value ("patch_base", 0ull) == 0)
      refuse ("There is no free memory near Special K in %s", session->exe ().c_str ());
  }
  else
  {
    for (const Build& b : builds) if (b.x86 == options.x86) build = &b;
    if (options.x86 && ! build->x86) refuse ("There is no 32-bit build, run tools\\livepatch.bat 32 first");
    image.emplace (build->image);
  }

  Lock          files (std::to_wstring (std::hash <std::wstring> () (lower_case (build->work.wstring ()))));
  const Sources sources (*build, { named.begin (), named.end () });

  // --- Which files ---

  std::set <const Source*> asked;
  for (const fs::path& file : options.all ? std::vector <fs::path> () : named)
  {
    if (_wcsicmp (file.filename ().c_str (), L"stdafx.cpp") == 0) refuse ("stdafx.cpp only holds the precompiled header, which needs a new build");

    const std::wstring name = sources.name_of (file);
    if (! name.starts_with (L"src\\") && ! name.starts_with (L"include\\"))
      refuse ("Only files in %s and %s can be patched", utf8 (build->checkout / "src").c_str (), utf8 (build->checkout / "include").c_str ());

    if (const Source* source = sources.find (file)) { asked.insert (source); continue; }

    const auto users = sources.users (file);
    if (is_source (file) && users.empty ()) refuse ("%s is not part of Special K's build", utf8 (file).c_str ());
    if (users.empty ())                     refuse ("No file in Special K's build uses %s yet: save the .cpp file that does", utf8 (file.filename ()).c_str ());
    asked.insert (users.begin (), users.end ());
  }

  bool       alone   = ! options.all && named.size () == 1 && asked.size () == 1 && is_source (named.front ()); // Not true if a header was edited too
  const auto records = session ? read_records (*session) : std::map <uint32_t, Record> ();

  std::vector <std::unique_ptr <Unit>> units;
  std::vector <std::string>            back;  // To the original code
  size_t                               current = 0, originals = 0, unreached = 0;

  // Compiling all files that use a header takes long
  std::optional <Affected> affected;
  if (! options.all && ! options.full && std::ranges::any_of (sources.all, [&](const auto& one) { return ! sources.edited_headers (one.second).empty (); }))
    affected.emplace (sources);

  std::map <std::string, std::string> codes;
  for (const auto& [name, file] : sources.edited)
    if (! is_source (name)) codes [utf8 (name)] = hex (Affected::checksum (file.text ()));

  const auto as_built = [&](const Source& source)
  {
    if (session && session->used (source.title)) back.push_back (source.title);
    else                                         ++originals;
  };

  for (const auto& [name, source] : sources.all)
  {
    const auto        headers  = sources.edited_headers (source);
    const bool        is_asked = options.all || asked.contains (&source);
    const std::string key      = sources.key (source), code = sources.key (source, codes);

    auto unit = std::make_unique <Unit> (source);
    unit->key  = key;
    unit->code = code;
    for (auto it = records.rbegin (); it != records.rend (); ++it)
      if (const auto patch = it->second.find (source.title); patch != it->second.end ()) unit->earlier.push_back (patch->second);

    const EarlierPatch* const last = unit->earlier.empty () ? nullptr : &unit->earlier.front ();

    if (! is_asked && ! session) continue;
    if (! is_asked && headers.empty () && (! last || last->headers == headers)) continue;

    // A check of one file is always complete, also to see whether this works at all
    if (is_asked && (alone || options.all) && ! session) { unit->complete = true; units.push_back (std::move (unit)); continue; }

    if (key.empty ()) { as_built (source); continue; }

    if (affected && ! sources.edited.contains (name) && ! affected->reaches (sources, source))
    {
      ++unreached;
      as_built (source);
      continue;
    }

    // A patch that was undone stays that way, until its file is saved again
    if (last && last->key == code && ! (is_asked && options.new_state) && (! is_asked || session->used (source.title) == last->sequence))
    {
      ++current;
      if (alone && is_asked) printf ("%s already runs like this, with #%u.\n", source.title.c_str (), last->sequence);
      continue;
    }

    if (const Compiled compiled (*build, source); compiled.code == code && compiled.unchanged)
    {
      if (alone && is_asked) printf ("No function changed.\n");
      as_built (source);
      continue;
    }
    units.push_back (std::move (unit));
  }

  if (units.size () > 1) alone = false;

  if (affected && ! affected->all.empty ()) printf ("Every file that uses it has to be compiled: %s.\n", affected->all.c_str ());

  // --- Compile and compare them ---

  std::optional <Precompiled>                precompiled;
  std::shared_future <std::shared_ptr <Map>> addresses; // Read while the first file is being compiled
  const size_t                compiled = units.size ();
  size_t                      failed   = 0;
  double                      compile_time = 0, compare_time = 0;
  const double                start = seconds ();

  if (! units.empty ())
  {
    // Large ones last would leave most threads without work
    std::ranges::stable_sort (units, std::greater (), [](const auto& unit) { return fs::file_size (unit->source->object); });
    if (! alone)
    {
      printf ("%zu file%s to compile%s.\n", units.size (), units.size () == 1 ? "" : "s", unreached ? (", the change does not reach " + std::to_string (unreached) + " others").c_str () : "");
      fflush (stdout);
    }

    std::map <std::string, Builder::Place, std::less <>> shared;
    for (const auto& [_, record] : records)
    {
      for (const auto& [__, patch] : record)
      {
        for (const auto& f : patch.functions)                 shared.insert_or_assign (f.name, Builder::Place { f.patch, f.rva });
        for (const auto& v : patch.variables) if (v.external) shared.insert_or_assign (v.name, Builder::Place { v.patch, v.rva });
      }
    }

    precompiled.emplace (*build, sources, codes);

    // The game needs some of it too
    MEMORYSTATUSEX memory = { sizeof (memory) };
    GlobalMemoryStatusEx (&memory);
    const unsigned threads = (unsigned)min (max (std::thread::hardware_concurrency (), 4u) - 2ull, max (memory.ullAvailPhys / (900ull << 20), 1ull));

    std::atomic <bool> cancel = false;
    addresses                 = std::async (std::launch::async, [&] { return std::make_shared <Map> (build->map, image->base, build->x86); }).share ();

    in_parallel (units.size (), threads, cancel, [&] { sources.check_unchanged (); }, [&](size_t i)
    {
      try { compile_and_compare (*units [i], *build, sources, *precompiled, *image, addresses, shared, options, cancel); }
      catch (const Refused& e)
      {
        if (! options.all || cancel) throw;
        printf ("%s: %s\n", units [i]->source->title.c_str (), e.what ());
        units [i]->compiled.reset ();
      }
    });
    sources.check_unchanged ();
    failed = std::erase_if (units, [](const auto& unit) { return ! unit->compiled; });

    // Those that do the same as before need no closer look
    std::erase_if (units, [&](const auto& unit)
    {
      if (unit->builder) return false;
      unit->compiled->write ();

      std::error_code ec;
      fs::remove (unit->object, ec);
      as_built (*unit->source);
      return true;
    });
    std::ranges::sort (units, std::less (), [](const auto& unit) { return unit->source->name; });
    agree_on_variables (units, records);
  }

  // A mistake in the header would not show otherwise, nor a class that changed
  else if (affected && ! affected->same && ! sources.edited_headers (sources.stdafx).empty ())
  {
    if (unreached && ! current) printf ("The change does not reach any of the %zu files that use it.\n", unreached);
    if (Compiled (*build, sources.stdafx).code != sources.key (sources.stdafx, codes)) precompiled.emplace (*build, sources, codes);
  }

  // --- What to do ---

  std::vector <PatchWriter::Unit> parts;
  size_t                          changed = 0, compared = 0;

  std::erase_if (units, [&](const auto& unit)
  {
    compile_time += unit->compile_time;
    compare_time += unit->compare_time;
    compared     += unit->builder->functions;
    unit->compiled->write ();

    if (unit->same ())
    {
      as_built (*unit->source);
      if (alone) print_changes (*unit, true), printf ("No function changed (%zu compared).\n", unit->builder->functions);
      return true;
    }

    print_changes (*unit, alone);
    changed += unit->builder->changed.size ();
    parts.push_back ({ unit->builder.get (), unit->source->title, build->work / from_utf8 (unit->source->stem + ".obj") });
    return false;
  });

  if (failed) refuse ("%zu file%s could not be compared", failed, failed == 1 ? "" : "s");

  if (parts.empty ())
  {
    if      (options.all)                                  printf ("No function changed (%zu compared).\n", compared);
    else if (compiled ? ! alone || ! compared : ! session) printf ("No function changed.\n");

    if (! back.empty ())     undo_or_redo (*session, { { "do", "undo" }, { "sources", back } });
    else if (session && ! current && originals && ! compiled)
      printf ("%s\n", alone ? (title + " already runs with the original code.").c_str () : "All of them already run with the original code.");
    else if (session && ! alone && current && ! compiled)
      printf ("%s already run like this.\n", named.size () == 1 ? "All files that use it" : "All of them");
    return;
  }

  // --- The patch ---

  const uint32_t    sequence = session ? session->info ["sequence"].get <uint32_t> () : 1;
  const std::string dll_name = "patch_" + std::to_string (sequence) + ".dll";
  const fs::path    dll      = (session ? session->folder : build->work) / dll_name, map = build->work / "patch.map";

  const double   write_start = seconds ();
  const uint64_t base        = build->x86 ? 0x10000000 : session ? session->info ["patch_base"].get <uint64_t> () : image->base + 0x10000000;
  link_patch (*build, *image, *precompiled, *units.front ()->original_debug, parts, title, sequence, base, dll, map);

  const double end = seconds ();

  if (parts.size () == 1)
    printf ("%zu of %zu functions changed. Compiled in %.1f s, compared in %.1f s, linked in %.1f s.\n", changed, compared, compile_time, compare_time, end - write_start);
  else
    printf ("%zu functions changed in %zu files. Compiled and compared in %.1f s, linked in %.1f s.\n", changed, parts.size (), write_start - start, end - write_start);

  if (! session)
  {
    printf ("This can be patched.\n");
    return;
  }

  write_record (*session, sequence, make_record (units, sources, sequence, Map (map, base, build->x86)));

  const json answer = request (*session, { { "do", "apply" }, { "file", dll_name }, { "undo", back } });
  if (! answer.value ("ok", false))
    refuse ("Special K refused: %s", answer.value ("message", "").c_str ());

  printf ("Patched %s: %s (%.1f ms).\n", session->exe ().c_str (), answer.value ("message", "").c_str (), answer.value ("ms", 0.0));
}

// --- Watching ---

// Its files that were saved
struct Folder
{
  fs::path              path;
  Handle                folder, changed;
  OVERLAPPED            overlapped = { };
  std::vector <DWORD>   buffer;

  explicit Folder (const fs::path& at) : path (at),
    folder  (CreateFileW (at.c_str (), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr)),
    changed (CreateEventW (nullptr, TRUE, FALSE, nullptr)), buffer (16384)
  {
    overlapped.hEvent = changed;
    listen ();
  }

  void listen ()
  {
    if (! ReadDirectoryChangesW (folder, buffer.data (), (DWORD)buffer.size () * 4, TRUE,
                                   FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE, nullptr, &overlapped, nullptr))
      refuse ("Cannot watch %s (error %lu)", utf8 (path).c_str (), GetLastError ());
  }

  // False if there were too many at once to tell
  bool read (std::set <fs::path>& files)
  {
    DWORD      bytes = 0;
    const bool known = GetOverlappedResult (folder, &overlapped, &bytes, FALSE) && bytes;

    for (const uint8_t* at = (const uint8_t*)buffer.data (); known; )
    {
      const auto* info = (const FILE_NOTIFY_INFORMATION*)at;
      if (info->Action != FILE_ACTION_REMOVED && info->Action != FILE_ACTION_RENAMED_OLD_NAME)
        files.insert (path / std::wstring (info->FileName, info->FileNameLength / 2));

      if (! info->NextEntryOffset) break;
      at += info->NextEntryOffset;
    }

    listen ();
    return known;
  }
};

// Where the user is looking
static void show_in_game (const fs::path& file, const std::string& error, const Options& options)
{
  std::string  line  = error;
  const size_t where = error.find (": error ");

  if (where != std::string::npos) line = error.substr (error.find_last_of ("\\\n", where) + 1);
  line.resize (min (line.find_first_of ("\r\n"), line.size ()));
  if (line.ends_with (':')) line.pop_back (); // A list follows

  try
  {
    const Session session = choose_session (find_sessions (), options.pid);
    request (session, { { "do", "report" }, { "message", where != std::string::npos ? line : utf8 (file.filename ()) + ": " + line } });
  }
  catch (const std::exception&) { }
}

static void watch (const fs::path& at, const Options& options)
{
  constexpr size_t Many = 10; // More at once are not edits by hand, but another branch

  const fs::path checkout = Build::find (at).front ().checkout;

  Folder       src (checkout / "src"), include (checkout / "include");
  Folder*      folders [] = { &src, &include };
  const HANDLE changed [] = { src.changed, include.changed };

  printf ("Watching %s. Press Ctrl+C to stop.\n", utf8 (checkout).c_str ());

  std::map <uint64_t, std::string>        games;      // By when they started
  std::map <fs::path, fs::file_time_type> handled;    // The save of each file that was dealt with
  std::set <fs::path>                     saved, unresolved;
  std::string                             problem;

  // Those that are not as they were built, and that something in the build uses
  const auto edited_files = [&](const Build& build)
  {
    const Sources       sources (build);
    std::set <fs::path> files;
    for (const auto& [name, file] : sources.edited)
      if (sources.all.contains (name) || ! sources.users (checkout / name).empty ()) files.insert (file.now.empty () ? checkout / name : file.now);
    return files;
  };

  // The build that a running game uses
  const auto build_of = [&](const std::vector <Session>& sessions) -> std::optional <Build>
  {
    for (const Build& build : Build::find (at))
      for (const Image image (build.image); const Session& s : sessions)
        if (s.runs (image) && (! options.pid || s.pid () == options.pid)) return build;
    return std::nullopt;
  };

  const auto too_many = [&](size_t count)
  {
    printf ("%zu files are not as they were built, which is too many to patch. Build them with tools\\livepatch.bat.\n"
            "Until then, only files that are saved from now on will be patched.\n", count);
  };

  // False if it failed for a reason that another save can't have changed
  const auto try_update = [&](const std::vector <fs::path>& files, bool last_try)
  {
    std::map <fs::path, fs::file_time_type> times;
    std::error_code                         ec;
    for (const auto& file : files) times [file] = fs::last_write_time (file, ec);

    try
    {
      update (files, options);
      return true;
    }
    catch (const std::exception& e)
    {
      if (std::ranges::any_of (times, [&](const auto& time) { return fs::last_write_time (time.first, ec) != time.second; }))
      {
        printf ("Saved again meanwhile.\n");
        return true;
      }
      const bool again = dynamic_cast <const Unresolved*> (&e) != nullptr;
      if (again) unresolved.insert (files.begin (), files.end ());
      if (! last_try) return false;

      printf ("%s\n%s", e.what (), again ? "It is tried again after the next patch.\n" : "");
      show_in_game (files.front (), e.what (), options);
      return false;
    }
  };

  for (bool first = true; ; first = false)
  {
    fflush (stdout);

    // Editors save in several steps
    const DWORD which = WaitForMultipleObjects ((DWORD)std::size (changed), changed, FALSE, first ? 0 : saved.empty () ? 1000 : 200);

    try
    {
      if (which < std::size (folders))
      {
        if (! folders [which]->read (saved))
          for (const Build& build : Build::find (at)) saved.merge (edited_files (build));
        continue;
      }

      // A game that just started has none of the edits
      const auto sessions = find_sessions ();

      for (auto it = games.begin (); it != games.end (); )
      {
        if (std::any_of (sessions.begin (), sessions.end (), [&](const Session& s) { return s.started () == it->first; })) { ++it; continue; }

        printf ("\n%s has ended.\n", it->second.c_str ());
        if (options.pid) return;
        it = games.erase (it);
      }

      for (const Session& session : sessions)
      {
        if (games.contains (session.started ()) || (options.pid && session.pid () != options.pid)) continue;

        const std::string name  = session.exe () + " (" + std::to_string (session.pid ()) + ")";
        const auto        build = build_of ({ session });
        games [session.started ()] = name;

        printf ("\n%s runs %s.\n", name.c_str (), build ? "this build" : "another build of Special K and can't be patched");
        if (! build) continue;

        auto edited = edited_files (*build);
        if (edited.size () > Many) { too_many (edited.size ()); continue; }

        for (const auto& file : edited) handled.erase (file);
        saved.merge (edited);
      }

      if (first && games.empty ())
      {
        if (options.pid) { printf ("No game with this process ID can be patched.\n"); return; }
        printf ("No game is running yet.\n");
      }

      if (saved.empty ()) continue;

      const auto                   build = build_of (sessions);
      const std::optional <Sources> sources = build ? std::optional <Sources> (std::in_place, *build) : std::nullopt;
      std::vector <fs::path>       files;

      for (const auto& file : saved)
      {
        std::error_code ec;
        const auto      written = fs::last_write_time (file, ec);
        if (ec && ! (sources && sources->edited.contains (sources->name_of (file)))) continue;
        if (fs::is_directory (file, ec)) continue;

        if (const auto it = handled.find (file); it != handled.end () && it->second == written) continue;

        const bool used = sources && ! sources->users (file).empty ();
        if (! is_source (file) && ! is_header (file) && ! used) continue;
        handled [file] = written;

        SYSTEMTIME now;
        GetLocalTime (&now);
        printf ("%s%02u:%02u:%02u %s\n", files.empty () ? "\n" : "", now.wHour, now.wMinute, now.wSecond, utf8 (fs::relative (file, checkout)).c_str ());

        if      (games.empty ())                              printf ("No game is running. It will be patched when one starts.\n");
        else if (sources && ! is_source (file) && ! used)     printf ("No file in the build uses it yet: save the .cpp file that does.\n");
        else if (sources && is_source (file) && ! used && ! sources->find (file)) printf ("It is not part of Special K's build.\n");
        else                                                  files.push_back (file);
      }
      saved.clear ();
      fflush (stdout);

      if (files.size () > Many && build)
      {
        // Back on the branch that was built, they are all as they were
        if (const size_t edited = edited_files (*build).size (); edited > Many) { too_many (edited); continue; }
      }
      if (files.empty ()) continue;

      // Together if possible, because one can need the other. A mistake in one of them should not keep the rest from being used
      bool any = try_update (files, files.size () == 1);
      if (! any && files.size () > 1)
      {
        for (const auto& file : files)
        {
          printf ("%s\n", utf8 (fs::relative (file, checkout)).c_str ());
          any |= try_update ({ file }, true);
        }
      }

      // What an earlier one needs may be there now
      if (any && ! unresolved.empty ())
      {
        for (const auto& file : std::exchange (unresolved, { }))
        {
          if (std::ranges::count (files, file)) continue;
          printf ("%s again\n", utf8 (fs::relative (file, checkout)).c_str ());
          try_update ({ file }, true);
        }
      }
      problem.clear ();
    }
    catch (const std::exception& e)
    {
      // Such as a file that something else has open, or a build that is still being made. Try again
      if (problem != e.what ()) printf ("\n%s\n", e.what ());
      problem = e.what ();
    }
  }
}

static void status ()
{
  const auto sessions = find_sessions ();
  if (sessions.empty ()) printf ("No game is running with a Special K that can be patched.\n");

  for (const auto& s : sessions)
  {
    printf ("%s (%lu), Special K %s\n", s.exe ().c_str (), s.pid (), s.info.value ("version", "").c_str ());

    std::string rest;
    for (const auto& p : s.info ["patches"])
    {
      const std::string name = "#" + std::to_string (p.value ("sequence", 0u)) + " " + p.value ("source", "");
      if (p.value ("used", false)) printf ("  %s, %u function%s\n", name.c_str (), p.value ("changed", 0u), p.value ("changed", 0u) == 1 ? "" : "s");
      else rest += (rest.empty () ? "" : ", ") + name + (p.value ("undone", false) ? " (undone)" : " (replaced)");
    }
    if (! rest.empty ()) printf ("  Not used: %s\n", rest.c_str ());
  }
}

static int usage ()
{
  printf ("Usage: sk-live check  <all | file.cpp or header> [--new-state] [--full] [--32]\n"
          "       sk-live patch  <file.cpp or header> [--new-state] [--full] [--pid <process ID>]\n"
          "       sk-live watch  [folder] [--new-state] [--full] [--pid <process ID>]\n"
          "       sk-live undo   [all | <file.cpp>] [--pid <process ID>]\n"
          "       sk-live redo   [<file.cpp>] [--pid <process ID>]\n"
          "       sk-live status\n");
  return 1;
}

int wmain (int argc, wchar_t** argv)
{
  SetConsoleOutputCP (CP_UTF8);
  seconds ();

  std::vector <std::wstring> words;
  Options                    options;

  for (int i = 1; i < argc; ++i)
  {
    const std::wstring word = argv [i];
    if      (word == L"--new-state")              options.new_state = true;
    else if (word == L"--full")                   options.full      = true;
    else if (word == L"--32")                     options.x86       = true;
    else if (word == L"--pid" && i + 1 < argc)    options.pid       = wcstoul (argv [++i], nullptr, 10);
    else if (word.starts_with (L"--"))            return usage ();
    else                                          words.push_back (word);
  }

  if (words.empty ()) return usage ();
  const std::wstring command = words [0];

  try
  {
    if ((command == L"check" || command == L"patch") && words.size () == 2)
    {
      options.apply = command == L"patch";
      options.all   = ! options.apply && words [1] == L"all";
      update ({ options.all ? fs::current_path () / L"all" : fs::absolute (words [1]) }, options);
    }
    else if (command == L"watch" && words.size () <= 2)
    {
      options.apply = true;
      watch (words.size () == 2 ? fs::path (words [1]) : fs::current_path (), options);
    }
    else if ((command == L"undo" || command == L"redo") && words.size () <= 2)
    {
      json what = { { "do", utf8 (command) } };
      if (words.size () == 2)
      {
        if (words [1] == L"all") what ["all"]    = true;
        else                     what ["source"] = utf8 (fs::path (words [1]).filename ());
      }
      undo_or_redo (choose_session (find_sessions (), options.pid), what);
    }
    else if (command == L"status" && words.size () == 1)
      status ();
    else
      return usage ();
  }
  catch (const std::exception& e)
  {
    printf ("%s\n", e.what ());
    return 1;
  }
  return 0;
}
