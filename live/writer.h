// Makes the object files that a patch is linked from: a copy of each recompiled one, and one with tables for Special K.
#pragma once

#include "builder.h"

// Hand-made, with what the compiler can't make
struct TableObject
{
  struct Part { const char* name; uint32_t flags; std::vector <uint8_t> data; std::vector <std::pair <uint32_t, std::pair <uint32_t, uint16_t>>> relocs; };

  bool                             x86;
  std::vector <Part>               parts;
  std::vector <uint8_t>            symbols, strings;
  std::map <std::string, uint32_t> index;

  uint32_t symbol (const std::string& name, int16_t section = 0, uint32_t value = 0, uint16_t type = 0)
  {
    const auto [it, inserted] = index.emplace (name, (uint32_t)index.size ());
    if (inserted)
    {
      append (symbols, 0u);
      append (symbols, (uint32_t)(4 + strings.size ()));
      append (symbols, value);
      append (symbols, section);
      append (symbols, type);
      append (symbols, (uint8_t)IMAGE_SYM_CLASS_EXTERNAL);
      append (symbols, (uint8_t)0);
      strings.insert (strings.end (), name.c_str (), name.c_str () + name.size () + 1);
    }
    return it->second;
  }

  void write (const fs::path& path) const
  {
    const uint32_t        start = 20 + 40 * (uint32_t)parts.size ();
    std::vector <uint8_t> headers, body;

    for (const Part& part : parts)
    {
      IMAGE_SECTION_HEADER h = { };
      memcpy (h.Name, part.name, strlen (part.name));
      h.SizeOfRawData    = (DWORD)part.data.size ();
      h.PointerToRawData = start + (DWORD)body.size ();
      h.Characteristics  = part.flags;
      body.insert (body.end (), part.data.begin (), part.data.end ());

      if (! part.relocs.empty ())
      {
        const bool many = part.relocs.size () >= 0xFFFF;
        h.PointerToRelocations = start + (DWORD)body.size ();
        h.NumberOfRelocations  = many ? 0xFFFF : (WORD)part.relocs.size ();
        if (many)
        {
          h.Characteristics |= IMAGE_SCN_LNK_NRELOC_OVFL;
          append (body, (uint32_t)part.relocs.size () + 1);
          append (body, 0u);
          append (body, (uint16_t)0);
        }
        for (const auto& [at, target] : part.relocs)
        {
          append (body, at);
          append (body, target.first);
          append (body, target.second);
        }
      }
      append (headers, h);
    }

    IMAGE_FILE_HEADER file = { };
    file.Machine              = x86 ? IMAGE_FILE_MACHINE_I386 : IMAGE_FILE_MACHINE_AMD64;
    file.NumberOfSections     = (WORD)parts.size ();
    file.PointerToSymbolTable = start + (DWORD)body.size ();
    file.NumberOfSymbols      = (DWORD)index.size ();

    std::vector <uint8_t> out;
    append (out, file);
    out.insert (out.end (), headers.begin (), headers.end ());
    out.insert (out.end (), body   .begin (), body   .end ());
    out.insert (out.end (), symbols.begin (), symbols.end ());
    append (out, (uint32_t)(4 + strings.size ()));
    out.insert (out.end (), strings.begin (), strings.end ());
    write_file (path, out);
  }
};

// A copy of a recompiled object file, in which the linker only sees what belongs in the patch
struct CopiedObject
{
  const Object&         object;
  std::vector <uint8_t> data    = object.data;
  std::vector <uint8_t> symbols = { }, strings = { };
  uint32_t              count   = 0;
  std::set <std::string> names  = { };

  // So the linker can tell where something ended up
  std::string mark (const std::string& name, const Symbol& y) { return mark (name, y.section, y.value); }
  std::string mark (const std::string& name, int32_t section, uint32_t value)
  {
    if (! names.insert (name).second) return name;

    append (symbols, 0u);
    append (symbols, (uint32_t)(get <uint32_t> (object.data.data (), object.string_table) + strings.size ()));
    append (symbols, value);
    if (object.big) append (symbols, section);
    else            append (symbols, (int16_t)section);
    append (symbols, (uint16_t)0x20);
    append (symbols, (uint8_t)IMAGE_SYM_CLASS_EXTERNAL);
    append (symbols, (uint8_t)0);

    strings.insert (strings.end (), name.c_str (), name.c_str () + name.size () + 1);
    ++count;
    return name;
  }

  // Type 0 means that there is nothing to do
  void ignore (const Reloc& r) { memset (data.data () + r.raw + 8, 0, 2); }

  void write (const fs::path& path)
  {
    // Exports and default libraries of the original
    for (const Section& s : object.sections)
      if (s.name == ".drectve") memset (data.data () + s.raw, ' ', s.size);

    const uint32_t old_size = get <uint32_t> (data.data (), object.string_table), new_size = old_size + (uint32_t)strings.size (),
                   total    = object.symbol_count + count;

    memcpy (data.data () + object.string_table,     &new_size, 4);
    memcpy (data.data () + (object.big ? 52 : 12), &total,    4);

    data.resize (object.string_table + old_size);
    data.insert (data.end (), strings.begin (), strings.end ());
    data.insert (data.begin () + object.string_table, symbols.begin (), symbols.end ());
    write_file (path, data);
  }
};

class PatchWriter
{
public:
  struct Unit { Builder* builder; std::string source; fs::path object; };

  PatchWriter (std::vector <Unit>& units, const Image& image) : units (units), image (image)
  {
    for (const Unit& unit : units) copies.push_back ({ unit.builder->edited });
  }

  void write (const fs::path& tables_path, const std::string& title, uint32_t sequence);

  // Its address in the patch, from the map file that the linker wrote. Nothing if it was not needed.
  static std::optional <uint32_t> address (const Map& patch, const std::string& name, bool external, size_t unit, size_t number)
  {
    const auto it = patch.publics.find (external ? name : variable_mark (unit, number));
    if (it == patch.publics.end ()) return std::nullopt;
    return it->second;
  }

private:
  using Name = Builder::Name;

  // What was found to be needed: a section, or the part of it between two symbols
  struct Part
  {
    size_t unit; const Section* section; uint32_t start, end;
    auto operator<=> (const Part&) const = default;
  };

  struct Site { size_t unit; const Section* section; uint32_t at; uint16_t type; uint32_t module, target; int32_t addend; };

  std::vector <Unit>&                                 units;
  const Image&                                        image;
  std::vector <CopiedObject>                          copies;
  std::unordered_map <Name, std::pair <size_t, const Symbol*>> defined; // By any of the files. Of an inline function the first counts, as for the linker
  std::set <Part>                                     needed;
  std::vector <Part>                                  work;
  std::vector <Site>                                  sites;
  std::unordered_set <Name>                           jumps;            // Functions that need an address in the patch

  static std::string variable_mark (size_t unit, size_t number) { return "sk_live_v" + std::to_string (unit) + "_" + std::to_string (number); }

  // A name in the patch that leads to it
  std::string reference (size_t unit, const Symbol& y)
  {
    if (y.external ()) return std::string (y.name);
    return copies [unit].mark ("sk_live_y" + std::to_string (unit) + "_" + std::to_string (y.index), y);
  }

  // The same for a place in a section, with what has to be added
  std::pair <std::string, uint32_t> reference (size_t unit, const Section& s, uint32_t at)
  {
    if (s.shared ()) return { std::string (s.key->name), at - s.key->value };
    return { copies [unit].mark ("sk_live_s" + std::to_string (unit) + "_" + std::to_string (s.number), s.number, 0), at };
  }

  void need (size_t unit, const Section& s, uint32_t start, uint32_t end)
  {
    const Part part { unit, &s, start, end };
    if (needed.insert (part).second) work.push_back (part);
  }

  void need (size_t unit, const Section& s)
  {
    // Another file has the one that is linked
    if (s.shared ())
      if (const auto& [first, y] = defined.at (s.key->name); first != unit) return need (first, *units [first].builder->edited.section (*y));

    need (unit, s, 0, s.size);

    for (const int32_t child : s.children)
      if (const Section& c = units [unit].builder->edited.sections [child - 1]; c.kept ()) need (unit, c);
  }

  void need (size_t unit, const Symbol& y)
  {
    const Section& s = *units [unit].builder->edited.section (y);

    // The jump tables of all functions share a section, for example
    if (s.comdat () || y.name == s.name) return need (unit, s);

    uint32_t end = s.size;
    for (const Symbol* other : s.symbols)
      if (other->value > y.value) end = min (end, other->value);
    need (unit, s, y.value, end);
  }

  void follow (const Part& part)
  {
    Builder& b = *units [part.unit].builder;

    for (const Reloc& r : part.section->relocs)
    {
      if (r.at < part.start || r.at >= part.end || r.kind == Reloc::Other || r.kind == Reloc::SectionNumber) continue;

      const Symbol&  y  = *r.symbol;
      const Section* to = b.edited.section (y);
      const int64_t  add = b.edited.addend (*part.section, r);

      if (r.kind == Reloc::Thread)
      {
        const auto offset = b.existing_tls (y.name);
        if (! offset)
          refuse ("New thread_local variable %s, which needs a new build", readable (y.name).c_str ());
        sites.push_back ({ part.unit, part.section, r.at, r.type, 0, *offset, (int32_t)add });
        continue;
      }

      // The patch's own: constants, and what is new
      if (to && (y.label () || to->constant ())) { need (part.unit, y); continue; }

      if (const auto target = b.existing (y.name))
      {
        // Must stay within the patch: unwind data and jump tables
        if (r.kind == Reloc::Image && ! part.section->code ())
        {
          if (to) need (part.unit, y);
          else    jumps.insert (y.name);
          continue;
        }

        // On x86, these refuse to work for a function in another DLL than their own address
        if (b.edited.x86 && ! to && y.name.starts_with ("__except_handler"))
        {
          jumps.insert (y.name);
          continue;
        }

        if (add != (int32_t)add || r.size () < 4)
          refuse ("Unexpected reference to %s", readable (y.name).c_str ());

        sites.push_back ({ part.unit, part.section, r.at, r.type, target->module, target->rva, (int32_t)add });
        continue;
      }

      if (to) need (part.unit, y);
      else if (const auto it = defined.find (y.name); it != defined.end ())
        need (it->second.first, *it->second.second);
    }
  }
};

inline void PatchWriter::write (const fs::path& tables_path, const std::string& title, uint32_t sequence)
{
  for (size_t u = 0; u < units.size (); ++u)
    for (const Symbol& y : units [u].builder->edited.symbols)
      if (y.defined () && y.external () && units [u].builder->edited.section (y)->kept ()) defined.emplace (y.name, std::pair { u, &y });

  struct Redirect { size_t unit; uint32_t module, from; const Symbol* to; };
  struct Init     { size_t unit; const Symbol* function; };

  std::vector <std::vector <Redirect>>            redirects (units.size ());
  std::vector <Init>                              inits;
  std::vector <std::pair <size_t, const Symbol*>> roots;

  // --- What the patch is for ---

  for (size_t u = 0; u < units.size (); ++u)
  {
    Builder& b = *units [u].builder;

    for (const Name name : b.changed)
    {
      const Symbol& y = *b.new_function (name).leader;
      redirects [u].push_back ({ u, 0, b.existing (name)->rva, &y });
      need (u, y);
    }

    // Those that other files can call go on doing so where they first were
    for (const Name name : b.added)
    {
      const Symbol& y = *b.defined (name);
      if (! y.external ()) continue;

      const auto home = b.shared.find (name);
      if (home != b.shared.end ()) redirects [u].push_back ({ u, home->second.module, home->second.rva, &y });
      if (home != b.shared.end () || ! b.edited.section (y)->shared ()) need (u, y), roots.push_back ({ u, &y });
    }

    for (const AddedVariable& v : b.variables)
      if (! v.patch && v.external && ! b.edited.section (*b.defined (v.name))->shared ()) need (u, *b.defined (v.name)), roots.push_back ({ u, b.defined (v.name) });

    // The runtime of a normal DLL would call these when it is loaded
    std::unordered_set <Name> original_names;
    for (const Symbol& y : b.original.symbols)
      if (y.defined ()) original_names.insert (y.name);

    for (const Section& s : b.edited.sections)
    {
      if (! s.kept () || ! s.name.starts_with (".CRT$X")) continue;

      // Belongs to a variable that another file has too
      const Section* owner = &s;
      while (owner->parent) owner = &b.edited.sections [owner->parent - 1];
      if (owner->shared () && defined.at (owner->key->name).first != u) continue;

      for (const Reloc& r : s.relocs)
      {
        const Name name = b.original_name (r.symbol->name);
        if ((! name.empty () && original_names.contains (name)) || ! b.needs_init (r.symbol->name) || ! r.symbol->defined ()) continue;
        inits.push_back ({ u, r.symbol });
        need (u, *r.symbol);
      }
    }
  }

  while (! work.empty ())
  {
    const Part part = work.back ();
    work.pop_back ();
    follow (part);
  }

  // --- What the linker sees of it ---

  std::set <std::tuple <size_t, const Section*, uint32_t>> fixed;
  for (const Site& site : sites) fixed.insert ({ site.unit, site.section, site.at });

  for (size_t u = 0; u < units.size (); ++u)
  {
    for (const Section& s : units [u].builder->edited.sections)
    {
      if (! s.kept ()) continue;
      for (const Reloc& r : s.relocs)
      {
        // The first part that starts after it, and the one before that
        auto it = needed.lower_bound (Part { u, &s, r.at + 1, 0 });
        const bool inside = it != needed.begin () && (--it)->unit == u && it->section == &s && r.at < it->end;

        if (! inside || fixed.contains ({ u, &s, r.at })) copies [u].ignore (r);
      }
    }
  }

  const bool x86     = image.x86;
  const uint32_t pointer = x86 ? 4 : 8;

  constexpr uint32_t Read  = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_ALIGN_16BYTES;
  constexpr uint32_t Code  = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_ALIGN_16BYTES;

  enum : int16_t { Tables = 1, Slots, Jumps, Placeholders };

  TableObject tables { x86 };
  tables.parts = { { ".skp",     Read                       },
                   { ".skpslot", Read | IMAGE_SCN_MEM_WRITE },
                   { ".text",    Code                       },
                   { ".skpdata", Read                       } };

  auto &out    = tables.parts [Tables - 1].data,   &code        = tables.parts [Jumps - 1].data;
  auto &relocs = tables.parts [Tables - 1].relocs, &code_relocs = tables.parts [Jumps - 1].relocs;

  // An address in the patch, filled in by the linker
  const auto rva = [&](const std::string& symbol, uint32_t offset = 0)
  {
    relocs.push_back ({ (uint32_t)out.size (), { tables.symbol (symbol), (uint16_t)(x86 ? IMAGE_REL_I386_DIR32NB : IMAGE_REL_AMD64_ADDR32NB) } });
    append (out, offset);
  };

  // The compiler puts an underscore in front of a name like this on x86, and so does the option that exports it
  const std::string header = x86 ? "_SKLivePatch" : "SKLivePatch";
  tables.symbol (header,          Tables);
  tables.symbol ("sk_live_slots", Slots);

  // Every outside name needs a definition for the linker. Functions that need an address in the patch, such as those that unwind data
  // refers to, get a real jump. The references to all others are fix-ups, so those are never used.
  std::vector <Builder::Place> jump_targets;
  std::unordered_set <Name>    seen;
  uint32_t                     placeholders = 0;

  for (const Unit& unit : units)
  {
    for (const Symbol& y : unit.builder->edited.symbols)
    {
      if (y.name.empty () || y.section != 0 || defined.contains (y.name) || seen.contains (y.name) ||
          ! (y.external () || y.storage == IMAGE_SYM_CLASS_WEAK_EXTERNAL))
        continue;

      if (const auto value = x86 ? Builder::fixed_value (y.name) : std::nullopt)
      {
        seen.insert (y.name);
        tables.symbol (std::string (y.name), IMAGE_SYM_ABSOLUTE, *value);
        continue;
      }

      const auto target = unit.builder->existing (y.name);
      if (! target) continue;
      seen.insert (y.name);

      if (jumps.contains (y.name))
      {
        const uint32_t at = (uint32_t)jump_targets.size () * 8, slot = (uint32_t)jump_targets.size () * pointer;
        tables.symbol (std::string (y.name), Jumps, at, 0x20);

        constexpr uint8_t Jmp [8] = { 0xFF, 0x25, 0, 0, 0, 0, 0xCC, 0xCC }; // jmp [slot]
        code.insert (code.end (), Jmp, Jmp + 8);
        memcpy (code.data () + at + 2, &slot, 4);
        code_relocs.push_back ({ at + 2, { tables.symbol ("sk_live_slots"), (uint16_t)(x86 ? IMAGE_REL_I386_DIR32 : IMAGE_REL_AMD64_REL32) } });

        jump_targets.push_back (*target);
      }
      else
        tables.symbol (std::string (y.name), Placeholders, 8 * placeholders++);
    }
  }

  tables.parts [Slots        - 1].data.resize (pointer * jump_targets.size () + 8);
  if (code.empty ()) code.push_back (0xCC);
  tables.parts [Placeholders - 1].data.resize (8ull * placeholders + 8);

  // --- The tables ---

  // The offset of each is known before anything is written
  size_t all_redirects = 0;
  for (const auto& list : redirects) all_redirects += list.size ();

  const uint32_t units_at     = sizeof (patch::Header),
                 fixups_at    = units_at     + (uint32_t)(units       .size () * sizeof (patch::Unit)),
                 slots_at     = fixups_at    + (uint32_t)(sites       .size () * sizeof (patch::Fixup)),
                 redirects_at = slots_at     + (uint32_t)(jump_targets.size () * sizeof (patch::Slot)),
                 inits_at     = redirects_at + (uint32_t)(all_redirects        * sizeof (patch::Redirect)),
                 names_at     = inits_at     + (uint32_t)(inits       .size () * sizeof (uint32_t));

  std::vector <uint8_t> names;
  const auto name = [&](const std::string& text)
  {
    const uint32_t at = names_at + (uint32_t)names.size ();
    names.insert (names.end (), text.c_str (), text.c_str () + text.size () + 1);
    return at;
  };

  const auto table = [&](uint32_t at, size_t count) { rva (header, at); append (out, (uint32_t)count); };

  append (out, patch::Header::Magic);
  append (out, patch::Header::Version);
  append (out, image.timestamp);
  append (out, image.size);
  append (out, image.pdb_guid);
  append (out, sequence);
  rva    (header, name (title));
  table  (units_at,  units       .size ());
  table  (fixups_at, sites       .size ());
  table  (slots_at,  jump_targets.size ());
  table  (inits_at,  inits       .size ());

  uint32_t at = redirects_at;
  for (size_t u = 0; u < units.size (); ++u)
  {
    rva    (header, name (units [u].source));
    table  (at, redirects [u].size ());
    append (out, (uint32_t)units [u].builder->added.size ());
    at += (uint32_t)(redirects [u].size () * sizeof (patch::Redirect));
  }

  for (const Site& s : sites)
  {
    const auto [symbol, offset] = reference (s.unit, *s.section, s.at);
    rva    (symbol, offset);
    append (out, s.type);
    append (out, (uint16_t)s.module);
    append (out, s.target);
    append (out, s.addend);
  }

  for (size_t i = 0; i < jump_targets.size (); ++i)
  {
    rva    ("sk_live_slots", (uint32_t)i * pointer);
    append (out, jump_targets [i].rva);
    append (out, jump_targets [i].module);
  }

  for (const auto& list : redirects)
  {
    for (const Redirect& r : list)
    {
      append (out, r.from);
      append (out, r.module);
      rva    (reference (r.unit, *r.to));
      rva    (header, name (readable (r.to->name)));
    }
  }

  for (const Init& init : inits)
    rva (reference (init.unit, *init.function));

  out.insert (out.end (), names.begin (), names.end ());

  // The linker leaves out what nothing refers to, but later patches may need it
  while (out.size () % 4) out.push_back (0);
  for (const auto& [unit, y] : roots) rva (reference (unit, *y));

  // To find them in the map file of the patch
  for (size_t u = 0; u < units.size (); ++u)
  {
    const auto& variables = units [u].builder->variables;
    for (size_t i = 0; i < variables.size (); ++i)
    {
      const Symbol& y = *units [u].builder->variable_symbol (i);
      const auto    holds = [&](const Part& p) { return p.unit == u && p.section->number == y.section && y.value >= p.start && y.value < max (p.end, p.start + 1); };
      if (! variables [i].patch && ! variables [i].external && std::ranges::any_of (needed, holds))
        copies [u].mark (variable_mark (u, i), y);
    }
    copies [u].write (units [u].object);
  }

  tables.write (tables_path);
}
