// sk_patch and sk_breakpoint: code stubs and hardware breakpoints. Part of server.cpp.
//
// Both work in the bridge (bridge/patch.inl, bridge/breakpoint.inl). Here the code is decoded, checked and assembled
// (x86.inl), and what the bridge saw is put into words: instructions, modules and values.

// Modules' images and their disassemblers, made when first needed
class CodeView
{
public:
  CodeView (const Reader& r) : m_r (r) { }
  ~CodeView () { m_dis.clear (); m_images.clear (); }

  const Image* image (const Mod& m)
  {
    auto& i = m_images [m.base];
    if (! i) i = std::make_unique <Image> (live_image (m_r, m));
    return i.get ();
  }

  // Never throws: empty if it cannot be decoded
  string text (u64 at, std::vector <BYTE>* bytes = nullptr)
  {
    const Mod* m = m_r.module_at (at);
    if (! m) return "";
    try
    {
      auto& d = m_dis [m->base];
      if (! d) d = std::make_unique <Disassembler> (*image (*m), m_r);
      const auto l = d->line (at);
      if (bytes) *bytes = l.bytes;
      return l.text;
    }
    catch (const Error&) { return ""; }
  }

  // The instruction that ends at ip, where the processor reports a data breakpoint on watched (size bytes). From the
  // function's start if that is known; otherwise, of those that end there, one that names the watched address (absolute
  // or RIP-relative, also mov's absolute form), else one that accesses memory, the longest
  u64 before (u64 ip, bool* guessed, u64 watched = 0, u64 size = 0)
  {
    *guessed = false;
    const Mod* m = m_r.module_at (ip);
    BYTE buf [48] = { };

    if (m)
    {
      const Image* i   = image (*m);
      const u64    rva = ip - m->base;
      const u64    fn  = i->function (rva);
      if (fn && rva - fn < 0x100000)
      {
        u64 at = fn, prev = 0;
        x86::Insn d;
        string    why;
        while (at < rva && x86::decode (i->b.data () + at, (size_t)(i->b.size () - at), i->x64, &d, &why)) { prev = at; at += d.length; }
        if (at == rva && prev) return m->base + prev;
      }
    }

    if (ip < 16 || ! m_r.read (ip - 16, buf, 16)) { *guessed = true; return ip; }
    *guessed = true;
    u64 best = 0;
    int best_score = -1;
    for (int back = 1; back <= 15; ++back)
    {
      const BYTE* p = buf + 16 - back;
      x86::Insn   d;
      string      why;
      if (! x86::decode (p, (size_t)back, m_r.x64, &d, &why) || d.length != back) continue;
      const bool moffs = ! d.modrm && d.disp_size; // mov to or from an absolute address (A0 to A3)
      int score = d.memory () || moffs ? 1 : 0;
      if (watched && moffs && d.disp_size >= 4)
      {
        u64 target = 0;
        memcpy (&target, p + d.disp_at, (size_t)d.disp_size);
        if (target >= watched && target < watched + (size ? size : 1)) score = 2;
      }
      else if (watched && d.memory () && d.disp_size == 4)
      {
        int32_t disp;
        memcpy (&disp, p + d.disp_at, 4);
        const u64 target = d.rip ? ip + (int64_t)disp : (! m_r.x64 && d.mod == 0) ? (u64)(uint32_t)disp : 0;
        if (target && target < watched + (size ? size : 1) && watched < target + 8) score = 2;
      }
      if (score >= best_score) { best = ip - back; best_score = score; } // Longer ones come later
    }
    return best ? best : ip;
  }

private:
  const Reader& m_r;
  std::map <u64, std::unique_ptr <Image>>        m_images;
  std::map <u64, std::unique_ptr <Disassembler>> m_dis;
};

static string replace_all (string s, const string& from, const string& to)
{
  for (size_t at = 0; (at = lower (s).find (from, at)) != string::npos; at += to.size ()) s.replace (at, from.size (), to);
  return s;
}

// ---- sk_patch ----------------------------------------------------------------------

struct Moved { u64 at; x86::Insn d; std::vector <BYTE> bytes; string text; };

static json tool_patch (const json& a)
{
  require (FULL, "Patching code");
  const Reader r = reader ();
  if (! bridge_has ("stub")) throw Error { "The game has an older bridge, without sk_patch; restart the game" };

  const u64  site = resolve (r, a.at ("at"));
  const bool x64  = r.x64;
  const Mod* m    = r.module_at (site);
  CodeView   view (r);

  // Where decoding can start, to know that the site is the start of an instruction
  u64 from = 0, fn_end = 0;
  if (a.contains ("from")) from = resolve (r, a ["from"]);
  else if (m)
  {
    u64 b = 0, e = 0;
    if (view.image (*m)->code_range (site - m->base, &b, &e)) { from = m->base + b; fn_end = m->base + e; }
  }
  if (! from)
    throw Error { "Cannot tell whether " + r.text (site) + " is the start of an instruction, as the start of its function is not known (32-bit code, "
                  "or code without unwind data). Pass from: an address at or before it where an instruction starts, e.g. the function's start" };
  if (from > site || site - from > 0x100000) throw Error { "from must be at or before the site, by at most 1 MB" };

  const u64 end = std::max (site + 80, fn_end);
  std::vector <BYTE> code ((size_t)(end - from));
  if (m && from >= m->base && end <= m->base + m->size) memcpy (code.data (), view.image (*m)->b.data () + (from - m->base), code.size ());
  else if (! r.read (from, code.data (), code.size ())) throw Error { "Not readable: " + r.text (from) + " to " + r.text (end) };

  auto decode_at = [&](u64 at, x86::Insn* d)
  {
    string why;
    if (! x86::decode (code.data () + (at - from), (size_t)(end - at), x64, d, &why)) throw Error { "Cannot decode the instruction at " + r.text (at) + ": " + why };
  };

  u64 at = from, prev = from;
  while (at < site) { x86::Insn d; decode_at (at, &d); prev = at; at += d.length; }
  if (at != site) throw Error { r.text (site) + " is not the start of an instruction: the one at " + r.text (prev) + " covers it" };

  // What is replaced: whole instructions, at least 5 bytes for the jump
  const int want = a.value ("length", 0);
  if (want && (want < 5 || want > 64)) throw Error { "length must be 5 to 64" };
  std::vector <Moved> moved;
  u64 len = 0;
  while (len < (u64)(want ? want : 5))
  {
    Moved mv;
    mv.at = site + len;
    decode_at (mv.at, &mv.d);
    mv.bytes.assign (code.begin () + (size_t)(mv.at - from), code.begin () + (size_t)(mv.at - from + mv.d.length));
    len += mv.d.length;
    moved.push_back (mv);
  }
  if (want && len != (u64)want)
    throw Error { "length " + std::to_string (want) + " ends inside the instruction at " + r.text (moved.back ().at) + ", which ends at " +
                  std::to_string (len) + "; the instructions are " + std::to_string (moved.size ()) + " long in all" };
  if (len > 64) throw Error { "The instructions to replace are longer than 64 bytes" };

  const u64 back = site + len;
  for (size_t k = 0; k < moved.size (); ++k)
  {
    const auto& mv = moved [k];
    if (mv.d.branch == x86::Insn::LOOP) throw Error { "The instruction at " + r.text (mv.at) + " (loop or jrcxz) cannot be moved" };
    if (mv.d.branch == x86::Insn::CALL && k + 1 < moved.size ())
      throw Error { "The call at " + r.text (mv.at) + " is not the last instruction replaced: a thread in the function it calls would return "
                    "into the middle of the jump. End the site with it, or start after it" };
    if (mv.d.rel_size)
    {
      const u64 t = x86::branch_target (mv.bytes.data (), mv.d, mv.at, x64);
      if (t > site && t < back) throw Error { "The jump at " + r.text (mv.at) + " leads into the bytes to be replaced" };
    }
    if (mv.bytes [0] == 0xCC) throw Error { "The bytes at " + r.text (mv.at) + " are int 3, which is padding after a function, not code to move" };
  }

  // Nothing else in this part of the function may jump into the middle of it
  json notes = json::array ();
  if (fn_end)
  {
    bool whole = true;
    for (u64 p = from; p < fn_end;)
    {
      x86::Insn d;
      string    why;
      if (! x86::decode (code.data () + (p - from), (size_t)(end - p), x64, &d, &why)) { whole = false; break; }
      if (d.rel_size)
      {
        const u64 t = x86::branch_target (code.data () + (p - from), d, p, x64);
        if (t > site && t < back) throw Error { "The code at " + r.text (p) + " jumps to " + r.text (t) + ", into the bytes to be replaced" };
      }
      p += d.length;
    }
    if (! whole) notes.push_back ("Only part of the function could be checked for jumps into the replaced bytes");
  }
  else notes.push_back ("The function's end is not known, so jumps into the replaced bytes from elsewhere were not looked for");
  notes.push_back ("Jump tables (switch), other parts of a split function, and code elsewhere are not checked for jumps into the replaced bytes");

  // The debugger engine must agree on the lengths
  json replaced = json::array ();
  for (auto& mv : moved)
  {
    std::vector <BYTE> b;
    mv.text = view.text (mv.at, &b);
    if (m && b.size () != mv.bytes.size ())
      throw Error { "The debugger engine reads the instruction at " + r.text (mv.at) + " with another length; it cannot be moved safely" };
    replaced.push_back ({ { "at", r.text (mv.at) }, { "bytes", hex_bytes (mv.bytes.data (), mv.bytes.size ()) }, { "code", mv.text } });
  }

  // The stub: the code as given, then a jump back
  const string text = replace_all (a.at ("code").get <string> (), "{back}", hex_text (back)) + "\njmp " + hex_text (back);
  x86::Options o = asm_options (r);
  o.orig = [&](u64 to, std::vector <BYTE>* out, string* why)
  {
    for (auto& mv : moved)
    {
      std::vector <BYTE> x;
      if (! x86::relocate (mv.bytes.data (), mv.d, x64, mv.at, to + out->size (), &x, why))
      { *why = "{orig}: the instruction at " + r.text (mv.at) + ": " + *why; return false; }
      out->insert (out->end (), x.begin (), x.end ());
    }
    return true;
  };

  std::vector <BYTE>        stub;
  std::vector <x86::Listed> list;
  string                    why;
  size_t size = x86::assemble (o, text, site, &stub, nullptr, &why) ? stub.size () : 256;
  u64    place = 0;
  for (int i = 0; ; ++i)
  {
    place = strtoull (ask_bridge ({ { "op", "stub" }, { "action", "place" }, { "near", hex_text (site) }, { "size", size } }) ["address"]
                      .get <string> ().c_str (), nullptr, 16);
    if (! x86::assemble (o, text, place, &stub, &list, &why)) throw Error { "Cannot assemble the stub: " + why };
    if (stub.size () <= size) break;
    if (i == 2) throw Error { "The stub's size does not settle" };
    size = stub.size ();
  }

  std::vector <BYTE> jump = { 0xE9, 0, 0, 0, 0 };
  const long long rel = (long long)(place - (site + 5));
  if (x64 && ! x86::fits32 (rel)) throw Error { "The stub is out of reach of the site" };
  x86::put32 (jump.data () + 1, rel);
  jump.resize ((size_t)len, 0x90);

  std::vector <BYTE> before (code.begin () + (size_t)(site - from), code.begin () + (size_t)(site - from + len));
  const json done = ask_bridge ({ { "op", "stub" }, { "action", "apply" }, { "site", hex_text (site) }, { "before", hex_bytes (before.data (), before.size ()) },
                                  { "bytes", hex_bytes (jump.data (), jump.size ()) }, { "stub", hex_text (place) }, { "size", size },
                                  { "stub_bytes", hex_bytes (stub.data (), stub.size ()) } });

  json lines = json::array ();
  for (auto& l : list)
    if (! l.bytes.empty ()) lines.push_back ({ { "at", hex_text (l.at) }, { "bytes", hex_bytes (l.bytes.data (), l.bytes.size ()) }, { "source", l.source } });

  return { { "site", r.text (site) }, { "replaced", replaced }, { "length", len }, { "back", r.text (back) },
           { "jump", done.value ("after", "") }, { "stub", hex_text (place) }, { "stub_size", stub.size () }, { "stub_code", lines },
           { "notes", notes },
           { "note", "Undone (the jump taken out) on sk_detach, sk_restore and disconnect, unless something else changed the site since. The stub's "
                     "memory stays until the game closes, in case a thread is still in it" } };
}

// ---- sk_breakpoint -----------------------------------------------------------------

static json breakpoint_result (const Reader& r, json res, string kind, string type, size_t limit)
{
  // As the bridge has it, for read and stop
  kind = res.value ("kind", kind);
  const int size = res.value ("size", size_of (r, type));
  if (size_of (r, type) != size) type = size == 1 ? "u8" : size == 2 ? "u16" : size == 8 ? "u64" : "u32";

  const u64 watched = res.contains ("address") && res ["address"].is_string () ? strtoull (res ["address"].get <string> ().c_str (), nullptr, 16) : 0;

  CodeView view (r);
  json sites = json::array ();
  auto list = res ["sites"];
  res.erase ("sites");

  std::vector <json> order (list.begin (), list.end ());
  std::stable_sort (order.begin (), order.end (), [](const json& x, const json& y) { return x.value ("hits", 0) > y.value ("hits", 0); });

  for (size_t k = 0; k < order.size () && k < limit; ++k)
  {
    const json& s  = order [k];
    const u64   ip = strtoull (s ["ip"].get <string> ().c_str (), nullptr, 16);
    bool        guessed = false;
    const u64   at = kind == "execute" ? ip : view.before (ip, &guessed, watched, size);

    std::vector <BYTE> bytes;
    json j = { { "at", r.text (at) }, { "hits", s ["hits"] } };
    const string text = view.text (at, &bytes);
    if (! text.empty ()) { j ["code"] = text; j ["bytes"] = hex_bytes (bytes.data (), bytes.size ()); }
    else if (! r.module_at (at)) j ["code"] = "(outside modules: not decoded)";
    if (guessed) j ["guessed"] = "The function's start is not known: this is the likeliest instruction that ends where the processor stopped";
    if (kind != "execute") j ["next"] = r.text (ip);

    if (s.contains ("value") && kind != "execute")
    {
      const u64 v = strtoull (s ["value"].get <string> ().c_str (), nullptr, 16);
      BYTE b [8];
      memcpy (b, &v, 8);
      j ["value_after"] = value_json (r, type, b);
    }

    json stacks = json::array ();
    for (auto& st : s ["stacks"])
    {
      json frames = json::array ();
      for (auto& f : st ["frames"]) frames.push_back (r.text (strtoull (f.get <string> ().c_str (), nullptr, 16)));
      stacks.push_back ({ { "hits", st ["hits"] }, { "thread", st ["thread"] }, { "callers", frames } });
    }
    j ["stacks"] = stacks;
    if (s.contains ("other_stacks")) j ["hits_with_other_stacks"] = s ["other_stacks"];
    j ["thread"]   = s ["thread"];
    j ["first_ms"] = s ["first_ms"];
    j ["last_ms"]  = s ["last_ms"];
    sites.push_back (j);
  }

  res ["address"] = r.text (strtoull (res.value ("address", "0").c_str (), nullptr, 16));
  res ["instructions"] = sites;
  if (order.size () > limit) res ["more"] = order.size () - limit;
  if (res.value ("still_set", 0)) res ["warning"] = "Some threads still have the debug register set; sk_detach tries again";
  return res;
}

static json tool_breakpoint (const json& a)
{
  require (FULL, "Breakpoints");
  const Reader r = reader ();
  if (! bridge_has ("breakpoint")) throw Error { "The game has an older bridge, without breakpoints; restart the game" };

  const string action = a.value ("action", "start");
  const string kind   = a.value ("kind", "write");
  const int    size   = kind == "execute" ? 1 : a.value ("size", 4);
  const string type   = a.value ("type", size == 1 ? "u8" : size == 2 ? "u16" : size == 8 ? "u64" : "u32");
  const size_t limit  = (size_t)std::clamp (a.value ("limit", 30), 1, 128);

  if (kind != "write" && kind != "readwrite" && kind != "execute") throw Error { "kind must be write, readwrite or execute" };
  if (action == "start" && size_of (r, type) != size) throw Error { "type must have the breakpoint's size" };

  if (action == "read") return breakpoint_result (r, ask_bridge ({ { "op", "breakpoint" }, { "action", "read" }, { "quiet", true } }), kind, type, limit);
  if (action == "stop") return breakpoint_result (r, ask_bridge ({ { "op", "breakpoint" }, { "action", "stop" } }), kind, type, limit);
  if (action != "start") throw Error { "action must be start, read or stop" };

  const u64    at      = resolve (r, a.at ("at"));
  const double seconds = a.value ("seconds", 5.0);
  if (! (seconds > 0 && seconds <= 240)) throw Error { "seconds must be more than 0 and at most 240" };
  if (size != 1 && size != 2 && size != 4 && size != 8) throw Error { "size must be 1, 2, 4 or 8" };
  if (size == 8 && ! r.x64) throw Error { "A breakpoint of 8 bytes needs a 64-bit game" };
  if (at % size) throw Error { "The address must be a multiple of the size (" + std::to_string (size) + ")" };

  json q = { { "op", "breakpoint" }, { "action", "start" }, { "address", hex_text (at) }, { "kind", kind }, { "size", size },
             { "seconds", seconds }, { "depth", std::clamp (a.value ("depth", 6), 0, 7) }, { "max_hits", std::clamp (a.value ("max_hits", 100000), 1, 10000000) } };

  if (a.contains ("when"))
  {
    const json& w = a ["when"];
    if (! w.is_object ()) throw Error { "when must be an object: { \"equals\": value } or { \"changes_by\": number }" };
    for (auto& x : w.items ()) if (x.key () != "equals" && x.key () != "changes_by") throw Error { "Unknown key " + x.key () + " in when" };
    if (kind == "execute") throw Error { "when only goes with write and readwrite breakpoints" };
    if (w.contains ("equals"))
    {
      const auto b = value_bytes (r, type, w ["equals"]);
      q ["equals"] = hex_bytes (b.data (), b.size ());
    }
    else if (w.contains ("changes_by"))
    {
      if (! w ["changes_by"].is_number () || w ["changes_by"].get <double> () < 0) throw Error { "changes_by must be a number of 0 or more" };
      q ["changes_by"] = w ["changes_by"];
      q ["type"]       = type;
    }
    else throw Error { "when needs equals or changes_by" };
  }

  json started = ask_bridge (q);
  if (! a.value ("wait", true))
  {
    started ["address"] = r.text (at);
    started ["note"] = "Runs in the game until the time is up; read shows what it found so far, stop ends it";
    return started;
  }

  // Waits for the bridge to end it, by its own clock; a little longer, in case the game is slow to answer
  const ULONGLONG until = GetTickCount64 () + (ULONGLONG)(seconds * 1000) + 5000;
  while (GetTickCount64 () < until)
  {
    Sleep (200);
    const json s = ask_bridge ({ { "op", "breakpoint" }, { "action", "read" }, { "sites", false }, { "quiet", true } });
    if (s.value ("state", "").compare (0, 5, "ended") == 0) break;
  }
  return breakpoint_result (r, ask_bridge ({ { "op", "breakpoint" }, { "action", "stop" } }), kind, type, limit);
}
