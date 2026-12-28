// Reads what the compiler wrote into an object file about itself (/Z7): how it was compiled, from which exact
// source files, and which source line each piece of code came from.
#pragma once

#include "coff.h"

#include <bcrypt.h>

#include <algorithm>
#include <optional>

#pragma comment (lib, "bcrypt.lib")

struct BuildInfo
{
  std::string folder, compiler, source, arguments;
};

struct Checksum
{
  std::string file;
  std::string sha256; // Empty if the compiler used another kind
};

struct Line { uint32_t offset, number; bool inlined = false; };

// A source file, followed by the headers that differ in any of the versions that are compared, as if they were one file. Lines
// are counted through all of them. Without a changed header it is just the source file.
struct Listing
{
  struct File { std::string path; uint32_t lines_before; };

  std::vector <File>    files;
  std::vector <uint8_t> text;
  uint32_t              lines = 0;

  void add (const std::string& path, const std::vector <uint8_t>& content)
  {
    files.push_back ({ path, lines });
    text .insert    (text.end (), content.begin (), content.end ());
    if (! content.empty () && content.back () != '\n') text.push_back ('\n');
    lines += (uint32_t)std::count (text.end () - (text.size () - size), text.end (), '\n');
    size   = text.size ();
  }

  // To add to its line numbers
  std::optional <uint32_t> lines_before (std::string_view path) const
  {
    for (const File& file : files)
      if (file.path.size () == path.size () && _strnicmp (file.path.c_str (), path.data (), path.size ()) == 0) return file.lines_before;
    return std::nullopt;
  }

private:
  size_t size = 0;
};

struct DebugInfo
{
  BuildInfo              build;
  std::vector <Checksum> files;

  // Lines in the files of the listing, not in other headers, of each function. Code from another function that is inlined
  // there has its own lines, if that one is in the listing too.
  std::unordered_map <std::string_view, std::vector <Line>> lines;

  explicit DebugInfo (const Object& object)
  {
    read_build (object);
    if (build.source.empty ())
      refuse ("The object file does not say how it was compiled, use tools\\livepatch.bat");

    read_files (object);
  }

  void read_lines (const Object& object, const Listing& listing)
  {
    for (const auto& [at, name] : file_names) before [at] = listing.lines_before (name);

    read_direct  (object);
    read_inlined (object);
  }

  fs::path source () const { return from_utf8 (build.folder) / from_utf8 (build.source); }

  template <typename F> static void subsections (const Object& object, const Section& s, F&& each)
  {
    const uint8_t* d = object.bytes (s);

    for (uint32_t at = 4; at + 8 <= s.size; )
    {
      const uint32_t type = get <uint32_t> (d, at), size = get <uint32_t> (d, at + 4);
      each (type, at + 8, size);
      at += 8 + ((size + 3) & ~3u);
    }
  }

private:
  std::unordered_map <uint32_t, std::string>              file_names; // By offset in the list of files
  std::unordered_map <uint32_t, std::optional <uint32_t>> before;     // Nothing if it is not in the listing

  void read_build (const Object& object)
  {
    constexpr uint16_t LF_PRECOMP = 0x1509, LF_BUILDINFO = 0x1603, LF_SUBSTR_LIST = 0x1604, LF_STRING_ID = 0x1605;

    for (const Section& s : object.sections)
    {
      // The latter in the one that holds the precompiled header
      if ((s.name != ".debug$T" && s.name != ".debug$P") || s.size < 8) continue;

      const uint8_t* d = object.bytes (s);

      std::vector <uint32_t> records; // Offsets
      for (uint32_t at = 4; at + 4 <= s.size; at += 2 + get <uint16_t> (d, at))
        records.push_back (at);

      // Types from the precompiled header come first
      uint32_t first = 0x1000;
      if (get <uint16_t> (d, records [0] + 2) == LF_PRECOMP)
        first = get <uint32_t> (d, records [0] + 4) + get <uint32_t> (d, records [0] + 8) - 1;

      const auto record = [&](uint32_t id, uint16_t type) -> const uint8_t*
      {
        if (id < first || id - first >= records.size () || get <uint16_t> (d, records [id - first] + 2) != type)
          return nullptr;
        return d + records [id - first] + 4;
      };

      // Long strings are split into several
      const auto string = [&](uint32_t id)
      {
        std::string    text;
        const uint8_t* p = record (id, LF_STRING_ID);
        if (! p) return text;

        if (const uint8_t* list = record (get <uint32_t> (p), LF_SUBSTR_LIST))
        {
          for (uint32_t i = 0; i < get <uint32_t> (list); ++i)
          {
            if (const uint8_t* part = record (get <uint32_t> (list, 4 + 4ull * i), LF_STRING_ID))
              text += (const char*)part + 4;
          }
        }
        return text + ((const char*)p + 4);
      };

      for (uint32_t i = (uint32_t)records.size (); i-- > 0; )
      {
        const uint8_t* p = record (first + i, LF_BUILDINFO);
        if (! p || get <uint16_t> (p) < 5) continue;

        build = { string (get <uint32_t> (p, 2)),  string (get <uint32_t> (p, 6)),
                  string (get <uint32_t> (p, 10)), string (get <uint32_t> (p, 18)) };
        return;
      }
    }
  }

  void read_files (const Object& object)
  {
    constexpr uint32_t Strings = 0xF3, Checksums = 0xF4;

    for (const Section& s : object.sections)
    {
      if (s.name != ".debug$S") continue;

      const uint8_t* d       = object.bytes (s);
      uint32_t       strings = 0, list = 0, list_size = 0;

      subsections (object, s, [&](uint32_t type, uint32_t at, uint32_t size)
      {
        if (type == Strings)   strings = at;
        if (type == Checksums) list = at, list_size = size;
      });

      if (! strings || ! list) continue;

      for (uint32_t at = 0; at + 6 <= list_size; )
      {
        const uint8_t* entry = d + list + at;
        const uint8_t  size  = entry [4], kind = entry [5];

        Checksum file { (const char*)d + strings + get <uint32_t> (entry) };
        if (kind == 3)
          file.sha256.assign ((const char*)entry + 6, size);

        file_names [at] = file.file;
        files.push_back (std::move (file));

        at += (6 + size + 3) & ~3u;
      }
    }
  }

  void read_direct (const Object& object)
  {
    constexpr uint32_t Lines = 0xF2;

    for (const Section& s : object.sections)
    {
      if (s.name != ".debug$S") continue;

      const uint8_t* d = object.bytes (s);

      subsections (object, s, [&](uint32_t type, uint32_t at, uint32_t size)
      {
        if (type != Lines) return;

        const Symbol* function = nullptr;
        for (const Reloc& r : s.relocs)
          if (r.at == at) function = r.symbol;
        if (! function) return;

        auto& out = lines [function->name];

        for (uint32_t block = at + 12; block + 12 <= at + size; block += get <uint32_t> (d, block + 8))
        {
          const auto first = before [get <uint32_t> (d, block)];
          if (! first) continue;

          for (uint32_t i = 0; i < get <uint32_t> (d, block + 4); ++i)
          {
            const uint32_t line = get <uint32_t> (d, block + 16 + 8ull * i) & 0xFFFFFF;
            if (line < 0xF00F00) // Higher ones are instructions for the debugger
              out.push_back ({ get <uint32_t> (d, block + 12 + 8ull * i), *first + line });
          }
        }
      });
    }

    for (auto& [name, list] : lines)
      std::stable_sort (list.begin (), list.end (), [](const Line& a, const Line& b) { return a.offset < b.offset; });
  }

  struct Inlinee { uint32_t file, line; };

  void read_inlined (const Object& object)
  {
    constexpr uint32_t Symbols     = 0xF1, InlineeLines = 0xF6;
    constexpr uint16_t S_LPROC32   = 0x110F, S_GPROC32  = 0x1110, S_LPROC32_ID = 0x1146, S_GPROC32_ID = 0x1147,
                       S_INLINESITE = 0x114D, S_INLINESITE2 = 0x115D;

    std::unordered_map <uint32_t, Inlinee> inlinees; // Where each function starts

    const auto each = [&](uint32_t wanted, auto&& f)
    {
      for (const Section& s : object.sections)
        if (s.name == ".debug$S")
          subsections (object, s, [&](uint32_t type, uint32_t at, uint32_t size) { if (type == wanted) f (s, object.bytes (s), at, at + size); });
    };

    each (InlineeLines, [&](const Section&, const uint8_t* d, uint32_t at, uint32_t end)
    {
      const bool extra = get <uint32_t> (d, at) == 1; // Lists other files too
      for (at += 4; at + 12 <= end; at += 12 + (extra ? 4 + 4 * get <uint32_t> (d, at + 12) : 0))
        inlinees [get <uint32_t> (d, at)] = { get <uint32_t> (d, at + 4), get <uint32_t> (d, at + 8) };
    });

    each (Symbols, [&](const Section& s, const uint8_t* d, uint32_t at, uint32_t end)
    {
      std::vector <Line>* function = nullptr;
      size_t              r        = 0;

      for (; at + 4 <= end; at += 2 + get <uint16_t> (d, at))
      {
        const uint16_t kind = get <uint16_t> (d, at + 2);

        if (kind == S_LPROC32 || kind == S_GPROC32 || kind == S_LPROC32_ID || kind == S_GPROC32_ID)
        {
          while (r < s.relocs.size () && s.relocs [r].at < at + 32) ++r;
          function = r < s.relocs.size () && s.relocs [r].at == at + 32 ? &lines [s.relocs [r].symbol->name] : nullptr;
        }
        else if (function && (kind == S_INLINESITE || kind == S_INLINESITE2))
        {
          const auto it = inlinees.find (get <uint32_t> (d, at + 12));
          if (it != inlinees.end ())
            add_inlined (*function, it->second, d + at + (kind == S_INLINESITE ? 16 : 20), d + at + 2 + get <uint16_t> (d, at));
        }
      }
    });
  }

  // A small program that says which code comes from which line. The function around it comes first, so this one counts.
  void add_inlined (std::vector <Line>& lines, const Inlinee& inlinee, const uint8_t* p, const uint8_t* end)
  {
    enum : uint32_t { CodeOffset = 1, ChangeCodeOffset = 3, ChangeCodeLength = 4, ChangeFile = 5, ChangeLineOffset = 6,
                      ChangeCodeOffsetAndLineOffset = 11, ChangeCodeLengthAndCodeOffset = 12 };

    struct Range { uint32_t start, end, line; bool listed; };
    std::vector <Range> ranges;

    const auto number = [&]() -> uint32_t
    {
      const uint32_t size = ! (*p & 0x80) ? 1 : ! (*p & 0x40) ? 2 : 4;
      if (p + size > end) { p = end; return 0; }

      uint32_t value = *p & (size == 1 ? 0x7F : size == 2 ? 0x3F : 0x1F);
      for (uint32_t i = 1; i < size; ++i) value = value << 8 | p [i];
      p += size;
      return value;
    };
    const auto with_sign = [](uint32_t v) { return v & 1 ? 0 - (v >> 1) : v >> 1; };

    uint32_t code = 0, line = inlinee.line;
    auto     first = before [inlinee.file];

    const auto add = [&](uint32_t length)
    {
      if (! ranges.empty () && ! ranges.back ().end) ranges.back ().end = code;
      ranges.push_back ({ code, length ? code + length : 0, first.value_or (0) + line, first.has_value () });
    };

    while (p < end)
    {
      const uint32_t operation = number ();
      if (operation == 0 || p >= end) break; // Only padding is left
      const uint32_t value = number ();

      switch (operation)
      {
        case CodeOffset:
        case ChangeCodeOffset:              code += value; add (0);                                        break;
        case ChangeCodeLength:              if (! ranges.empty ()) ranges.back ().end = code + value;
                                            code += value;                                                 break;
        case ChangeFile:                    first = before [value];                                        break;
        case ChangeLineOffset:              line += with_sign (value);                                     break;
        case ChangeCodeOffsetAndLineOffset: code += value & 0xF; line += with_sign (value >> 4); add (0);  break;
        case ChangeCodeLengthAndCodeOffset: code += number (); add (value);                                break;
      }
    }

    for (const Range& r : ranges)
    {
      if (! r.listed || r.end <= r.start) continue;

      const auto after = [&](uint32_t offset) { return std::upper_bound (lines.begin (), lines.end (), offset, [](uint32_t at, const Line& l) { return at < l.offset; }); };

      const auto last = after (r.end);
      Line       rest = last != lines.begin () ? *std::prev (last) : Line { r.end, 0 }; // The line around it goes on after it
      rest.offset = r.end;

      const auto from = std::lower_bound (lines.begin (), lines.end (), r.start, [](const Line& l, uint32_t at) { return l.offset < at; });
      lines.insert (lines.erase (from, last), { Line { r.start, r.line, true }, rest });
    }
  }
};

inline std::string sha256 (const std::vector <uint8_t>& data)
{
  std::string hash (32, '\0');
  if (BCryptHash (BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)data.data (), (ULONG)data.size (), (PUCHAR)hash.data (), 32) != 0)
    refuse ("Cannot calculate a checksum");
  return hash;
}

// Lets the linker resolve the types in the precompiled header without linking its code
inline void write_pch_types (const Object& stdafx, const fs::path& path)
{
  struct Part { const char* name; const uint8_t* bytes; uint32_t size, flags; };

  std::vector <Part> parts;
  std::string        marker;
  bool               first = true;

  for (const Section& s : stdafx.sections)
  {
    if (s.name == ".debug$P" || s.name == ".debug$T")
      parts.push_back ({ s.name.data (), stdafx.bytes (s), s.size, s.flags });
    else if (s.name == ".debug$S" && first)
    {
      parts.insert (parts.begin (), { s.name.data (), stdafx.bytes (s), s.size, s.flags });
      first = false;
    }
  }

  for (const Symbol& y : stdafx.symbols)
    if (y.name.find ("PchSym") != std::string_view::npos) marker = y.name;

  if (marker.empty () || parts.size () < 2)
    refuse ("stdafx.obj does not hold a precompiled header");

  static const uint8_t zero [4] = { };
  parts.push_back ({ ".rdata\0", zero, 4, IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_ALIGN_4BYTES });

  std::vector <uint8_t> out, body;
  const uint32_t        header = 20 + 40 * (uint32_t)parts.size ();

  for (const Part& part : parts)
    body.insert (body.end (), part.bytes, part.bytes + part.size);

  IMAGE_FILE_HEADER file = { };
  file.Machine              = stdafx.x86 ? IMAGE_FILE_MACHINE_I386 : IMAGE_FILE_MACHINE_AMD64;
  file.NumberOfSections     = (WORD)parts.size ();
  file.PointerToSymbolTable = header + (uint32_t)body.size ();
  file.NumberOfSymbols      = 2;
  append (out, file);

  uint32_t at = header;
  for (const Part& part : parts)
  {
    IMAGE_SECTION_HEADER h = { };
    memcpy (h.Name, part.name, 8);
    h.SizeOfRawData    = part.size;
    h.PointerToRawData = at;
    h.Characteristics  = part.flags;
    append (out, h);
    at += part.size;
  }
  out.insert (out.end (), body.begin (), body.end ());

  IMAGE_SYMBOL symbol = { };
  symbol.N.Name.Long   = 4;
  symbol.SectionNumber = (SHORT)parts.size ();
  symbol.StorageClass  = IMAGE_SYM_CLASS_EXTERNAL;
  out.insert (out.end (), (uint8_t*)&symbol, (uint8_t*)&symbol + 18);

  symbol = { };
  memcpy (symbol.N.ShortName, "@feat.00", 8);
  symbol.Value         = 0x10;
  symbol.SectionNumber = IMAGE_SYM_ABSOLUTE;
  symbol.StorageClass  = IMAGE_SYM_CLASS_STATIC;
  out.insert (out.end (), (uint8_t*)&symbol, (uint8_t*)&symbol + 18);

  append (out, (uint32_t)(4 + marker.size () + 1));
  out.insert (out.end (), marker.c_str (), marker.c_str () + marker.size () + 1);

  write_file (path, out);
}
