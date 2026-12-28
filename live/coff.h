// Reads object files, a linked DLL and its map file, for x64 and x86.
#pragma once

#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

// Something that can't be patched, with the reason for the user
struct Refused : std::runtime_error { using std::runtime_error::runtime_error; };

[[noreturn]] inline void refuse (const char* format, ...)
{
  char    text [2048];
  va_list args;
  va_start (args, format);
  vsnprintf (text, sizeof (text), format, args);
  va_end   (args);
  throw Refused (text);
}

inline std::string utf8 (const fs::path& path)
{
  const auto s = path.u8string ();
  return std::string (s.begin (), s.end ());
}

// As the linker writes it in the map: what the code page of Windows does not have becomes the closest thing
inline std::string ansi (const fs::path& path)
{
  const std::wstring name = path.wstring ();
  std::string        out (name.size () * 2 + 1, '\0');
  out.resize (WideCharToMultiByte (CP_ACP, 0, name.c_str (), (int)name.size (), out.data (), (int)out.size (), nullptr, nullptr));
  return out;
}

inline fs::path from_utf8 (std::string_view s)
{
  return fs::path (std::u8string (s.begin (), s.end ()));
}

template <typename T> T get (const void* p, size_t offset = 0)
{
  T value;
  memcpy (&value, (const uint8_t*)p + offset, sizeof (T));
  return value;
}

template <typename T> void append (std::vector <uint8_t>& out, const T& value)
{
  out.insert (out.end (), (const uint8_t*)&value, (const uint8_t*)&value + sizeof (T));
}

inline std::vector <uint8_t> read_file (const fs::path& path)
{
  FILE* f = _wfopen (path.c_str (), L"rb");
  if (! f) refuse ("Cannot open %s", utf8 (path).c_str ());

  std::vector <uint8_t> data ((size_t)fs::file_size (path));
  const bool            ok = fread (data.data (), 1, data.size (), f) == data.size ();
  fclose (f);

  if (! ok) refuse ("Cannot read %s", utf8 (path).c_str ());
  return data;
}

inline void write_file (const fs::path& path, const std::vector <uint8_t>& data)
{
  FILE*      f  = _wfopen (path.c_str (), L"wb");
  const bool ok = f && fwrite (data.data (), 1, data.size (), f) == data.size ();
  if (f) fclose (f);

  if (! ok) refuse ("Cannot write %s", utf8 (path).c_str ());
}

struct Symbol
{
  std::string_view name;
  uint32_t         index;
  uint32_t         value;
  int32_t          section;                 // From 1, 0 = defined elsewhere
  uint16_t         type;
  uint8_t          storage;
  uint8_t          aux;

  bool defined  () const { return section > 0;                           }
  bool external () const { return storage == IMAGE_SYM_CLASS_EXTERNAL;   }

  // Made up by the compiler, for a place in a function or what belongs to one
  bool label () const
  {
    if (name [0] == '$' || name [0] == '.') return true;
    if (storage != IMAGE_SYM_CLASS_STATIC || ! name.starts_with ("__")) return false;

    for (const std::string_view start : { "__ehhandler$", "__ehfuncinfo$", "__unwindfunclet$", "__unwindtable$", "__catch$", "__catchsym$", "__tryblocktable$", "__sehtable$" })
      if (name.starts_with (start)) return true;
    return false;
  }
};

struct Reloc
{
  enum Kind : uint8_t
  {
    Other,
    Absolute,                                // An address
    Image,                                   // Relative to the base of the DLL
    Relative,                                // To the end of the instruction
    Thread,                                  // Of a thread_local variable, or of debug information
    SectionNumber
  };

  uint32_t      at;
  uint16_t      type;                        // As in the file
  Kind          kind;
  uint8_t       after;                       // Bytes from its end to the end of the instruction
  uint8_t       bytes;
  uint32_t      raw;                         // Where it is in the file
  const Symbol* symbol;

  uint32_t size () const { return bytes; }

  Reloc (bool x86, uint32_t at, uint16_t type, uint32_t raw, const Symbol* symbol) :
    at (at), type (type), kind (Other), after (0), bytes (type ? 4 : 0), raw (raw), symbol (symbol)
  {
    if (x86)
    {
      switch (type)
      {
        case IMAGE_REL_I386_DIR32:    kind = Absolute;                 break;
        case IMAGE_REL_I386_DIR32NB:  kind = Image;                    break;
        case IMAGE_REL_I386_REL32:    kind = Relative;                 break;
        case IMAGE_REL_I386_SECREL:   kind = Thread;                   break;
        case IMAGE_REL_I386_SECTION:  kind = SectionNumber; bytes = 2; break;
      }
    }
    else
    {
      switch (type)
      {
        case IMAGE_REL_AMD64_ADDR64:  kind = Absolute;      bytes = 8; break;
        case IMAGE_REL_AMD64_ADDR32NB:kind = Image;                    break;
        case IMAGE_REL_AMD64_SECREL:  kind = Thread;                   break;
        case IMAGE_REL_AMD64_SECTION: kind = SectionNumber; bytes = 2; break;
        default:
          if (type >= IMAGE_REL_AMD64_REL32 && type <= IMAGE_REL_AMD64_REL32_5)
            kind = Relative, after = (uint8_t)(type - IMAGE_REL_AMD64_REL32);
      }
    }
  }
};

struct Section
{
  std::string_view            name;
  int32_t                     number;       // From 1
  uint32_t                    size;
  uint32_t                    raw;          // 0 = zeroes
  uint32_t                    flags;
  uint8_t                     selection = 0; // What the linker does if several objects have it, 0 = not a COMDAT
  int32_t                     parent = 0;   // The section that this one belongs to
  std::vector <int32_t>       children;
  std::vector <const Symbol*> symbols;
  std::vector <Reloc>         relocs;
  const Symbol*               leader = nullptr;
  const Symbol*               key    = nullptr; // The linker compares the name of this one. In a table of virtual functions it is not at the start

  bool code     () const { return flags & IMAGE_SCN_CNT_CODE;  }
  bool writable () const { return flags & IMAGE_SCN_MEM_WRITE; }
  bool constant () const { return ! code () && ! writable ();  }
  bool comdat   () const { return flags & IMAGE_SCN_LNK_COMDAT; }

  // Such as an inline function: any object that uses it has it, and one of them is linked
  bool shared   () const { return comdat () && selection != 0 && selection != IMAGE_COMDAT_SELECT_NODUPLICATES && key && key->external (); }
  bool kept     () const
  {
    return ! (flags & (IMAGE_SCN_LNK_INFO | IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_MEM_DISCARDABLE)) &&
           ! name.starts_with (".debug");
  }
};

struct Object
{
  std::vector <uint8_t> data;
  std::vector <Section> sections;
  std::vector <Symbol>  symbols;            // Indices match the file, unused ones have an empty name
  bool                  big;
  bool                  x86;
  uint32_t              symbol_table, symbol_size, symbol_count, string_table;

  std::unordered_map <std::string_view, std::string_view> weak; // The default of a weak symbol

  Object            (const Object&) = delete;
  Object& operator= (const Object&) = delete;

  explicit Object (const fs::path& path) : data (read_file (path))
  {
    const uint8_t* d = data.data ();

    big = get <uint16_t> (d) == 0 && get <uint16_t> (d, 2) == 0xFFFF;
    x86 = get <uint16_t> (d, big ? 6 : 0) == IMAGE_FILE_MACHINE_I386;

    uint32_t count, header;
    if (big)
    {
      if (get <uint16_t> (d, 4) < 2)
        refuse ("%s was made for link-time code generation, use tools\\livepatch.bat", utf8 (path.filename ()).c_str ());

      count        = get <uint32_t> (d, 44);
      symbol_table = get <uint32_t> (d, 48);
      symbol_count = get <uint32_t> (d, 52);
      symbol_size  = 20;
      header       = 56;
    }
    else
    {
      count        = get <uint16_t> (d, 2);
      symbol_table = get <uint32_t> (d, 8);
      symbol_count = get <uint32_t> (d, 12);
      symbol_size  = 18;
      header       = 20 + get <uint16_t> (d, 16);
    }
    string_table = symbol_table + symbol_count * symbol_size;

    sections.resize (count);
    symbols .resize (symbol_count);

    std::vector <std::pair <uint32_t, uint32_t>> relocs (count);

    for (uint32_t i = 0; i < count; ++i)
    {
      const auto h = get <IMAGE_SECTION_HEADER> (d, header + 40ull * i);
      Section&   s = sections [i];

      s.name   = short_name (header + 40 * i);
      s.number = (int32_t)i + 1;
      s.size   = h.SizeOfRawData;
      s.raw    = h.PointerToRawData;
      s.flags  = h.Characteristics;

      if (s.name.starts_with ("/"))
        s.name = string_at (string_table + (uint32_t)atoi (std::string (s.name.substr (1)).c_str ()));

      relocs [i] = { h.PointerToRelocations, h.NumberOfRelocations };

      if ((h.Characteristics & IMAGE_SCN_LNK_NRELOC_OVFL) && h.NumberOfRelocations == 0xFFFF)
        relocs [i] = { h.PointerToRelocations + 10, get <uint32_t> (d, h.PointerToRelocations) - 1 };
    }

    for (uint32_t i = 0; i < symbol_count; ++i)
    {
      const uint32_t at = symbol_table + i * symbol_size;
      Symbol&        y  = symbols [i];

      y.name    = get <uint32_t> (d, at) == 0 ? string_at (string_table + get <uint32_t> (d, at + 4)) : short_name (at);
      y.index   = i;
      y.value   = get <uint32_t> (d, at + 8);
      y.section = big ? get <int32_t> (d, at + 12) : get <int16_t> (d, at + 12);

      const uint8_t* rest = d + at + (big ? 16 : 14);
      y.type    = get <uint16_t> (rest);
      y.storage = rest [2];
      y.aux     = rest [3];

      const uint8_t* aux = d + at + symbol_size;

      if (y.storage == IMAGE_SYM_CLASS_WEAK_EXTERNAL && y.aux)
        weak_index.push_back ({ i, get <uint32_t> (aux) });

      if (y.defined ())
      {
        Section& s = sections [y.section - 1];

        if (y.storage == IMAGE_SYM_CLASS_STATIC && y.aux && y.value == 0 && y.name == s.name)
        {
          if (s.comdat ()) s.selection = aux [14];
          if (aux [14] == IMAGE_COMDAT_SELECT_ASSOCIATIVE)
            s.parent = get <uint16_t> (aux, 12) | (big ? get <uint16_t> (aux, 16) << 16 : 0);
        }
        else
          s.symbols.push_back (&y);
      }

      i += y.aux;
    }

    for (const auto& [from, to] : weak_index)
      weak [symbols [from].name] = symbols [to].name;

    for (Section& s : sections)
    {
      if (s.parent)
        sections [s.parent - 1].children.push_back (s.number);
      else if (s.comdat () && ! s.symbols.empty ())
        s.key = s.symbols.front ();

      for (const Symbol* y : s.symbols)
      {
        if ((y->external () || y->storage == IMAGE_SYM_CLASS_STATIC) && y->value == 0 && ! y->name.starts_with ("$LN"))
        {
          s.leader = y;
          break;
        }
      }

      const auto [at, n] = relocs [s.number - 1];
      s.relocs.reserve (n);
      for (uint32_t i = 0; i < n; ++i)
        s.relocs.emplace_back (x86, get <uint32_t> (d, at + 10ull * i), get <uint16_t> (d, at + 10ull * i + 8), at + 10 * i,
                               &symbols [get <uint32_t> (d, at + 10ull * i + 4)]);
    }
  }

  const Section* section (const Symbol& y) const { return y.defined () ? &sections [y.section - 1] : nullptr; }
  const uint8_t* bytes   (const Section& s) const { return s.raw ? data.data () + s.raw : nullptr;             }

  // Without the underscore that x86 puts in front of the names of C
  std::string_view c_name (std::string_view name) const { return x86 && name.starts_with ('_') ? name.substr (1) : name; }

  // What the compiler stored at a relocation
  int64_t addend (const Section& s, const Reloc& r) const
  {
    if (! s.raw) return 0;
    return r.size () == 8 ? get <int64_t> (bytes (s), r.at) : r.size () == 4 ? get <int32_t> (bytes (s), r.at) : 0;
  }

private:
  std::vector <std::pair <uint32_t, uint32_t>> weak_index;

  std::string_view string_at (uint32_t at) const { return (const char*)data.data () + at; }

  std::string_view short_name (uint32_t at) const
  {
    const char* p = (const char*)data.data () + at;
    return { p, strnlen (p, 8) };
  }
};

// The linked DLL, as a file
struct Image
{
  std::vector <uint8_t>              data;
  bool                               x86;
  uint32_t                           timestamp, size;
  uint64_t                           base;
  uint32_t                           tls = 0;     // Start of the thread_local variables
  GUID                               pdb_guid = { };
  std::vector <IMAGE_SECTION_HEADER> sections;

  explicit Image (const fs::path& path) : data (read_file (path))
  {
    const uint32_t pe   = get <uint32_t>          (data.data (), 60);
    const auto     file = get <IMAGE_FILE_HEADER> (data.data (), pe + 4);

    x86 = file.Machine == IMAGE_FILE_MACHINE_I386;

    const auto wide   = get <IMAGE_OPTIONAL_HEADER64> (data.data (), pe + 24);
    const auto narrow = get <IMAGE_OPTIONAL_HEADER32> (data.data (), pe + 24);
    const auto folder = [&](int which) { return x86 ? narrow.DataDirectory [which] : wide.DataDirectory [which]; };

    timestamp = file.TimeDateStamp;
    size      = x86 ? narrow.SizeOfImage : wide.SizeOfImage;
    base      = x86 ? narrow.ImageBase   : wide.ImageBase;

    for (uint32_t i = 0; i < file.NumberOfSections; ++i)
      sections.push_back (get <IMAGE_SECTION_HEADER> (data.data (), pe + 24 + file.SizeOfOptionalHeader + 40ull * i));

    std::vector <uint8_t> buffer;

    const auto debug = folder (IMAGE_DIRECTORY_ENTRY_DEBUG);
    if (read (debug.VirtualAddress, debug.Size, buffer))
    {
      for (size_t i = 0; i + sizeof (IMAGE_DEBUG_DIRECTORY) <= buffer.size (); i += sizeof (IMAGE_DEBUG_DIRECTORY))
      {
        const auto entry = get <IMAGE_DEBUG_DIRECTORY> (buffer.data (), i);
        if (entry.Type == IMAGE_DEBUG_TYPE_CODEVIEW)
          pdb_guid = get <GUID> (data.data (), entry.PointerToRawData + 4);
      }
    }

    // Its first member is the address of the initial values
    if (read (folder (IMAGE_DIRECTORY_ENTRY_TLS).VirtualAddress, 8, buffer))
      tls = (uint32_t)((x86 ? get <uint32_t> (buffer.data ()) : get <uint64_t> (buffer.data ())) - base);
  }

  bool read (uint32_t rva, uint32_t count, std::vector <uint8_t>& out) const
  {
    for (const auto& s : sections)
    {
      if (rva < s.VirtualAddress || rva - s.VirtualAddress >= max (s.Misc.VirtualSize, s.SizeOfRawData))
        continue;

      const uint32_t offset = rva - s.VirtualAddress;
      out.assign (count, 0);
      if (offset < s.SizeOfRawData)
        memcpy (out.data (), data.data () + s.PointerToRawData + offset, min (count, s.SizeOfRawData - offset));
      return count != 0;
    }
    return false;
  }
};

// Addresses from the map file
struct Map
{
  std::vector <uint8_t>                           data;
  std::unordered_map <std::string_view, uint32_t> publics;
  using Names = std::unordered_map <std::string_view, uint32_t>;
  std::unordered_map <std::string, Names>         objects;  // The same by object file in lower case, including static ones

  const Names& own (std::string_view object) const
  {
    static const Names none;
    const auto it = objects.find (lower (object));
    return it != objects.end () ? it->second : none;
  }

  static std::string lower (std::string_view name)
  {
    std::string out (name);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return out;
  }

  Map (const fs::path& path, uint64_t base, bool x86) : data (read_file (path))
  {
    publics.reserve (200000);

    std::unordered_map <std::string_view, Names*> known; // As it is written

    bool        statics = false;
    const char* p       = (const char*)data.data ();
    const char* end     = p + data.size ();

    while (p < end)
    {
      const char* eol = (const char*)memchr (p, '\n', end - p);
      if (! eol) eol = end;

      // <section>:<offset> <name> <address> <flags> <object>
      std::string_view fields [8];
      int              count = 0;

      for (const char* q = p; q < eol && count < 8; )
      {
        while (q < eol && (*q == ' ' || *q == '\r')) ++q;
        const char* start = q;
        while (q < eol &&  *q != ' ' && *q != '\r')  ++q;
        if (q > start) fields [count++] = { start, (size_t)(q - start) };
      }
      p = eol + 1;

      if (count == 2 && fields [0] == "Static" && fields [1] == "symbols")
        statics = true;

      if (count < 4 || fields [0].size () != 13 || fields [0] [4] != ':' || fields [2].size () != (x86 ? 8 : 16) || fields [0].starts_with ("0000"))
        continue;

      const uint64_t address = strtoull (fields [2].data (), nullptr, 16);
      if (address <= base) continue;

      const uint32_t rva = (uint32_t)(address - base);

      if (! statics)
        publics.emplace (fields [1], rva);

      const std::string_view object = fields [count - 1];
      if (! object.ends_with (".obj") && ! object.ends_with (".OBJ")) continue;

      Names*& names = known [object];
      if (! names) names = &objects [lower (object)];
      names->emplace (fields [1], rva);
    }

    if (publics.empty ())
      refuse ("%s has no symbols", utf8 (path).c_str ());
  }
};
