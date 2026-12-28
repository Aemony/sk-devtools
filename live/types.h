// Reads the types in an object file (/Z7): where each class was defined, and what it looks like in memory.
#pragma once

#include "codeview.h"

#include <dbghelp.h>

#include <format>
#include <map>
#include <mutex>
#include <set>

#pragma comment (lib, "dbghelp.lib")

// Scopes in a function are numbered, in hexadecimal with the letters A to P: "?x@?IB@??f@@YAXXZ@4HA" is x in scope 129 of f.
// Windows takes a number that starts with I (8) for something else, and gets the rest of the name wrong too. So those get
// a P (15) in front, which full_name takes away again.
inline bool hide_scope_numbers (std::string& name)
{
  bool any = false;
  for (size_t at = 1; (at = name.find ("?I", at)) != std::string::npos; ++at)
  {
    const size_t end = name.find_first_not_of ("ABCDEFGHIJKLMNOP", at + 1);
    if (end == at + 2 || end == std::string::npos || name.compare (end, 2, "@?") != 0) continue;
    if (name [at - 1] != '@' && ! isdigit ((unsigned char)name [at - 1])) continue;

    name.insert (at + 1, 1, 'P');
    any = true;
  }
  return any;
}

// On x86, "_f@12" is a __stdcall function in C style with 12 bytes of parameters. "?x@?6??f@@9@12@4HA" is a variable
// in it, for which Windows only knows the x64 name, without that number.
inline std::string without_parameters (std::string name)
{
  for (size_t at = 0; (at = name.find ("@@9@", at)) != std::string::npos; )
  {
    at += 4;
    const size_t end = name.find_first_not_of ("0123456789", at);
    if (end != std::string::npos && end != at && name [end] == '@') name.erase (at, end + 1 - at);
  }

  if (name.starts_with ("_") || name.starts_with ("@"))
    if (const size_t at = name.rfind ('@'); at != std::string::npos && at > 1 && at + 1 < name.size () && name.find_first_not_of ("0123456789", at + 1) == std::string::npos)
      return name.substr (1, at - 1);
  return name;
}

// As it would be in the source, with everything that tells it apart from others
inline std::string full_name (std::string_view name, DWORD flags = UNDNAME_COMPLETE)
{
  std::string mangled = without_parameters (std::string (name)), text;
  const bool  hidden = hide_scope_numbers (mangled);
  {
    // Windows can only do one at a time
    static std::mutex            lock;
    static char                  out [65536];
    const std::lock_guard <std::mutex> locked (lock);

    out [0] = '\0';
    UnDecorateSymbolName (mangled.c_str (), out, sizeof (out), flags);
    text = out;
  }

  for (size_t at = 0; hidden && (at = text.find ("'::`", at)) != std::string::npos; ++at)
  {
    const size_t start = at + 4, end = text.find_first_not_of ("0123456789", start);
    if (end == start || end == std::string::npos) continue;

    const std::string hex = std::format ("{:x}", strtoul (text.c_str () + start, nullptr, 10));
    if (hex.starts_with ("f8")) text.replace (start, end - start, std::to_string (strtoul (hex.c_str () + 1, nullptr, 16)));
  }
  return text;
}

inline std::string readable (std::string_view name) { return full_name (name, UNDNAME_NAME_ONLY); }

// The compiler names what is inside a function by counting: braces, lambdas and static variables. So something added
// renames all that comes after it. This leaves the numbers out: the same thing, or one of several in that function.
inline std::string general_name (const std::string& name)
{
  static const std::string_view counted [] = { "'::`", "<lambda_", "$TSS" };

  std::string out;
  out.reserve (name.size ());

  for (size_t i = 0; i < name.size (); )
  {
    bool found = false;
    for (const std::string_view before : counted)
    {
      if (name.compare (i, before.size (), before) != 0) continue;

      size_t end = i + before.size ();
      while (end < name.size () && (before [0] == '<' ? isxdigit ((unsigned char)name [end]) : isdigit ((unsigned char)name [end]))) ++end;
      if (end == i + before.size ()) continue;

      out  += before;
      out  += '#';
      i     = end;
      found = true;
      break;
    }
    if (! found) out += name [i++];
  }
  return out;
}

inline bool inside_function (const std::string& general_name) { return general_name.find ("'::`#'") != std::string::npos; }

class Types
{
public:
  struct Type
  {
    uint32_t    id;
    std::string name, general; // Readable
    std::string shown;         // Shorter, for messages
    uint32_t    line;          // Where it is defined in the listing, 0 = in another header
    uint64_t    size;
    bool        enumeration;

    // These have no name of their own
    bool closure () const { return name.ends_with (">") && name.rfind ("<lambda_") != std::string::npos && name.find ('>', name.rfind ("<lambda_")) == name.size () - 1; }
    bool unnamed () const { return closure () || (name.ends_with (">") && name.rfind ("<unnamed-") != std::string::npos && name.find ('>', name.rfind ("<unnamed-")) == name.size () - 1); }
  };

  std::vector <Type>                              all;       // Complete ones, without those that all files get from the precompiled header
  std::unordered_map <std::string_view, uint32_t> variables; // The type of each

  Types (const Object& object, const Listing& listing, const Types* precompiled) : precompiled (precompiled)
  {
    read_records   (object, ".debug$T");
    if (! records.empty () && records [0].kind == LF_PRECOMP)
    {
      first     = get <uint32_t> (records [0].data) + get <uint32_t> (records [0].data, 4) - 1;
      first_own = first + 1;
    }
    read_types     (&listing);
    read_variables (object);
  }

  // Those in the precompiled header itself. Reading them takes a while, so their names are only looked up when needed
  explicit Types (const Object& stdafx) : precompiled (nullptr)
  {
    read_records (stdafx, ".debug$P");
    if (records.empty ()) read_records (stdafx, ".debug$T");
  }

  // All files get these, so they are compared once: which classes changed, and which are new. warnings: enumerations
  static std::vector <std::string> compare_precompiled (Types& before, Types& now, std::vector <std::string>& warnings)
  {
    before.read_types (nullptr);
    now   .read_types (nullptr);

    std::vector <std::string> changed;
    for (const Type& type : now.all)
    {
      if (type.closure ()) continue;

      const Type* old = before.find (type.name);
      if (type.enumeration)
      {
        if (old) before.compare_values (*old, now, type, warnings);
      }
      else if (! old) now.fresh.insert (type.name);
      else if (before.layout (*old) != now.layout (type)) changed.push_back (changed_text (*old, type));
    }
    return changed;
  }

  // Values can be stored somewhere, in the running game or in a file
  void compare_values (const Type& old, const Types& others, const Type& now, std::vector <std::string>& warnings) const
  {
    const auto after = others.values (now);
    for (const auto& [name, value] : values (old))
    {
      const auto it = after.find (name);
      if (it == after.end () || it->second == value) continue;
      warnings.push_back (now.shown + ": the value of " + name + " changed, what was stored before keeps the old one");
      return;
    }
  }

  static std::string changed_text (const Type& old, const Type& now)
  {
    return now.shown + (now.size != old.size ? " (" + std::to_string (old.size) + " bytes, now " + std::to_string (now.size) + ")" : "");
  }

  // By its full name
  const Type* find (const std::string& name) const
  {
    const auto it = definitions.find (name);
    return it != definitions.end () ? &all [it->second [0]] : nullptr;
  }

  const Types* const precompiled;

  // What it looks like in memory
  std::string layout (const Type& type) const
  {
    const Record& r = *record (type.id);
    std::string   out = std::to_string (type.size) + " {";

    each_field (r, [&](const Field& f)
    {
      if (f.kind == Field::Member)  out += " " + std::to_string (f.value) + " " + std::string (f.name) + ": " + describe (f.type) + ";";
      if (f.kind == Field::Base)    out += " " + std::to_string (f.value) + " base "    + describe (f.type) + ";";
      if (f.kind == Field::Virtual) out += " virtual;";
    });
    return out + " }";
  }

  std::map <std::string, int64_t> values (const Type& enumeration) const
  {
    std::map <std::string, int64_t> out;
    each_field (*record (enumeration.id), [&](const Field& f)
    {
      if (f.kind == Field::Value) out [std::string (f.name)] = f.value;
    });
    return out;
  }

  // The type of a variable, with the layout of every class from the listing that it can lead to
  std::string signature (std::string_view variable) const
  {
    const auto it = variables.find (variable);
    if (it == variables.end ()) return "";

    std::set <uint32_t>    seen;
    std::set <std::string> own;
    follow (it->second, seen, own);

    std::string out = describe (it->second);
    for (const auto& text : own) out += "\n" + text;
    return out;
  }

private:
  enum : uint16_t
  {
    LF_MODIFIER   = 0x1001, LF_POINTER  = 0x1002, LF_PROCEDURE = 0x1008, LF_MFUNCTION = 0x1009, LF_ARGLIST    = 0x1201,
    LF_FIELDLIST  = 0x1203, LF_BITFIELD = 0x1205, LF_BCLASS    = 0x1400, LF_VBCLASS   = 0x1401, LF_IVBCLASS   = 0x1402,
    LF_INDEX      = 0x1404, LF_VFUNCTAB = 0x1409, LF_ENUMERATE = 0x1502, LF_ARRAY     = 0x1503, LF_CLASS      = 0x1504,
    LF_STRUCTURE  = 0x1505, LF_UNION    = 0x1506, LF_ENUM      = 0x1507, LF_PRECOMP   = 0x1509, LF_MEMBER     = 0x150D,
    LF_STMEMBER   = 0x150E, LF_METHOD   = 0x150F, LF_NESTTYPE  = 0x1510, LF_ONEMETHOD = 0x1511, LF_INTERFACE  = 0x1519,
    LF_BINTERFACE = 0x151A, LF_STRING_ID = 0x1605, LF_UDT_SRC_LINE = 0x1606
  };

  struct Record { uint16_t kind; const uint8_t *data, *end; };

  struct Field
  {
    enum { Member, Base, Virtual, Value } kind;
    uint32_t         type;
    int64_t          value; // Offset, or the value itself
    std::string_view name;
  };

  struct Name { std::string full, general; };

  std::vector <Record>                                   records;
  uint32_t                                               first = 0x1000, first_own = 0x1000;
  mutable std::unordered_map <uint32_t, Name>            names;       // Of classes, also those only declared
  mutable std::mutex                                     names_lock;  // For those in the precompiled header
  std::unordered_map <std::string, std::vector <size_t>> definitions; // In all, by full name
  std::set <std::string>                                 fresh;       // In the precompiled header, and not in the original one

  // Nothing if it is a basic type
  const Record* record (uint32_t id) const
  {
    if (id >= first_own) return id - first < records.size () ? &records [id - first] : nullptr;
    return precompiled ? precompiled->record (id) : nullptr;
  }

  // Of a class or enumeration
  Name name_of (uint32_t id) const
  {
    if (id < first_own && precompiled) return precompiled->name_of (id);

    const std::lock_guard <std::mutex> locked (names_lock);
    const auto [it, inserted] = names.try_emplace (id);
    if (inserted)
    {
      const std::string name = header (*record (id)).name;
      it->second = { name, general_name (name) };
    }
    return it->second;
  }

  static int64_t number (const uint8_t*& p)
  {
    const uint16_t v = get <uint16_t> (p);
    p += 2;
    if (v < 0x8000) return v;

    int64_t value = 0;
    size_t  size  = 0;
    switch (v)
    {
      case 0x8000: value = get <int8_t>   (p); size = 1; break;
      case 0x8001: value = get <int16_t>  (p); size = 2; break;
      case 0x8002: value = get <uint16_t> (p); size = 2; break;
      case 0x8003: value = get <int32_t>  (p); size = 4; break;
      case 0x8004: value = get <uint32_t> (p); size = 4; break;
      case 0x8009:
      case 0x800A: value = get <int64_t>  (p); size = 8; break;
      default:     refuse ("Unknown number in the debug information (%x)", v);
    }
    p += size;
    return value;
  }

  static std::string_view text (const uint8_t*& p)
  {
    const std::string_view s = (const char*)p;
    p += s.size () + 1;
    return s;
  }

  static constexpr uint16_t Declaration = 0x80;

  static bool is_class (uint16_t kind)
  {
    return kind == LF_CLASS || kind == LF_STRUCTURE || kind == LF_UNION || kind == LF_INTERFACE;
  }

  // Of a class or enumeration
  static uint32_t field_list (const Record& r) { return get <uint32_t> (r.data, r.kind == LF_ENUM ? 8 : 4); }

  struct Header { uint16_t properties; uint64_t size; std::string name, shown; };

  static Header header (const Record& r)
  {
    const uint8_t* p = r.data;
    Header         h = { get <uint16_t> (p, 2), 0 };

    p += r.kind == LF_ENUM ? 12 : r.kind == LF_UNION ? 8 : 16;
    if (r.kind != LF_ENUM) h.size = number (p);

    const std::string_view name   = text (p);
    std::string_view       unique = h.properties & 0x200 ? text (p) : std::string_view ();

    h.name = h.shown = name;
    if (! unique.starts_with (".?A")) return h;

    // Ends with a hash if only this source file has it
    unique = unique.substr (0, unique.find ('`'));

    constexpr DWORD Type = 0x2000;

    h.name = full_name (unique.substr (1), Type);
    for (const char* kind : { "class ", "struct ", "union ", "enum " })
      if (h.name.starts_with (kind)) { h.name.erase (0, strlen (kind)); break; }

    if (! (h.properties & Declaration)) h.shown = full_name (unique.substr (1), Type | UNDNAME_NAME_ONLY);
    return h;
  }

  void read_records (const Object& object, std::string_view section)
  {
    for (const Section& s : object.sections)
    {
      if (s.name != section || s.size < 8) continue;

      const uint8_t* d = object.bytes (s);
      for (uint32_t at = 4; at + 4 <= s.size; at += 2 + get <uint16_t> (d, at))
        records.push_back ({ get <uint16_t> (d, at + 2), d + at + 4, d + at + 2 + get <uint16_t> (d, at) });
      break;
    }
  }

  void read_types (const Listing* listing)
  {
    std::unordered_map <uint32_t, uint32_t>                lines;
    std::unordered_map <uint32_t, std::optional <uint32_t>> before; // By file
    for (const Record& r : records)
    {
      if (r.kind != LF_UDT_SRC_LINE) continue;

      const uint32_t id              = get <uint32_t> (r.data, 4);
      const auto     [it, inserted]  = before.try_emplace (id);
      const Record*  file            = inserted && listing ? record (id) : nullptr;

      if (file && file->kind == LF_STRING_ID) it->second = listing->lines_before ((const char*)file->data + 4);
      if (it->second)                         lines [get <uint32_t> (r.data)] = *it->second + get <uint32_t> (r.data, 8);
    }

    for (uint32_t id = first_own; id - first < records.size (); ++id)
    {
      const Record& r = *record (id);
      if (! is_class (r.kind) && r.kind != LF_ENUM) continue;

      const Header h = header (r);
      names [id] = { h.name, general_name (h.name) };
      if (h.properties & Declaration || ! definitions [h.name].empty () && ! listing) continue;

      const auto line = lines.find (id);
      definitions [h.name].push_back (all.size ());
      all.push_back ({ id, h.name, names [id].general, h.shown, line != lines.end () ? line->second : 0, h.size, r.kind == LF_ENUM });
    }
  }

  void read_variables (const Object& object)
  {
    constexpr uint32_t Symbols = 0xF1;

    for (const Section& s : object.sections)
    {
      if (s.name != ".debug$S") continue;

      const uint8_t* d = object.bytes (s);
      size_t         r = 0;

      DebugInfo::subsections (object, s, [&](uint32_t type, uint32_t at, uint32_t size)
      {
        if (type != Symbols) return;

        for (const uint32_t end = at + size; at + 4 <= end; at += 2 + get <uint16_t> (d, at))
        {
          const uint16_t kind = get <uint16_t> (d, at + 2);
          if (kind != 0x110C && kind != 0x110D && kind != 0x1112 && kind != 0x1113) continue; // S_[LG]DATA32, S_[LG]THREAD32

          while (r < s.relocs.size () && s.relocs [r].at < at + 8) ++r;
          if (r < s.relocs.size () && s.relocs [r].at == at + 8)
            variables [s.relocs [r].symbol->name] = get <uint32_t> (d, at + 4);
        }
      });
    }
  }

  template <typename F> void each_field (const Record& type, F&& each) const
  {
    for (const Record* r = record (field_list (type)); r && r->kind == LF_FIELDLIST; )
    {
      const Record* next = nullptr;

      for (const uint8_t* p = r->data; p + 2 <= r->end; )
      {
        if (*p >= 0xF0) { p += max (1, *p & 0xF); continue; } // Padding

        const uint16_t kind = get <uint16_t> (p), attributes = get <uint16_t> (p, 2);
        const uint32_t id   = get <uint32_t> (p, 4);
        p += 8;

        switch (kind)
        {
          case LF_MEMBER:     { const int64_t offset = number (p); each (Field { Field::Member, id, offset, text (p) }); break; }
          case LF_BCLASS:
          case LF_BINTERFACE: { const int64_t offset = number (p); each (Field { Field::Base,   id, offset });          break; }
          case LF_VBCLASS:
          case LF_IVBCLASS:   { p += 4; number (p); const int64_t index = number (p); each (Field { Field::Base, id, index }); break; }
          case LF_VFUNCTAB:   each (Field { Field::Virtual, id }); break;
          case LF_ENUMERATE:  { p -= 4; const int64_t value = number (p); each (Field { Field::Value, 0, value, text (p) }); break; }
          case LF_ONEMETHOD:  if (const int m = attributes >> 2 & 7; m == 4 || m == 6) p += 4; text (p); break;
          case LF_STMEMBER:
          case LF_METHOD:
          case LF_NESTTYPE:   text (p); break;
          case LF_INDEX:      next = record (id); break; // Long lists are split
          default:            refuse ("Unknown entry in the debug information (%x)", kind);
        }
      }
      r = next;
    }
  }

  std::string describe (uint32_t id) const
  {
    const Record* r = record (id);
    char          number_text [16];
    sprintf_s (number_text, "%x", id);
    if (! r) return number_text;

    const uint8_t* p = r->data;
    const auto     u = [&](size_t offset) { return get <uint32_t> (p, offset); };

    switch (r->kind)
    {
      case LF_MODIFIER:  return describe (u (0)) + " modified " + std::to_string (get <uint16_t> (p, 4));
      case LF_POINTER:   return describe (u (0)) + "* " + std::to_string (u (4));
      case LF_BITFIELD:  return describe (u (0)) + ":" + std::to_string (p [4]) + "@" + std::to_string (p [5]);
      case LF_ARRAY:     { const uint8_t* size = p + 8; return describe (u (0)) + "[" + std::to_string (number (size)) + " bytes]"; }
      case LF_PROCEDURE: return describe (u (0)) + " function (" + describe (u (8)) + ")";
      case LF_MFUNCTION: return describe (u (0)) + " " + describe (u (4)) + "::function (" + describe (u (16)) + ")";
      case LF_ARGLIST:
      {
        std::string out;
        for (uint32_t i = 0; i < u (0); ++i) out += describe (u (4 + 4ull * i)) + ",";
        return out;
      }
    }

    return is_class (r->kind) || r->kind == LF_ENUM ? name_of (id).general : "kind " + std::to_string (r->kind);
  }

  void follow (uint32_t id, std::set <uint32_t>& seen, std::set <std::string>& own) const
  {
    const Record* r = record (id);
    if (! r || ! seen.insert (id).second) return;

    if (r->kind == LF_MODIFIER || r->kind == LF_POINTER || r->kind == LF_ARRAY || r->kind == LF_BITFIELD)
      return follow (get <uint32_t> (r->data), seen, own);

    if (! is_class (r->kind)) return;

    if (id < first_own)
    {
      if (precompiled && precompiled->fresh.contains (name_of (id).full))
        if (const Type* type = precompiled->find (name_of (id).full)) own.insert (type->general + " " + precompiled->layout (*type));
      return;
    }

    const auto known = definitions.find (name_of (id).full);
    if (known == definitions.end ()) return;

    for (const size_t i : known->second)
    {
      const Type& type = all [i];
      if (type.enumeration || (type.id != id && ! seen.insert (type.id).second)) continue;

      if (type.line) own.insert (type.general + " " + layout (type));

      each_field (*record (type.id), [&](const Field& f)
      {
        if (f.kind == Field::Member || f.kind == Field::Base) follow (f.type, seen, own);
      });
    }
  }
};
