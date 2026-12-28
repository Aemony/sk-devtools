// Compares a recompiled object file with the original one: which functions changed, and which variable is which.
#pragma once

#include "match.h"
#include "patch.h"

#include <functional>
#include <optional>
#include <unordered_set>

// A variable that is not in the original build. Later patches of the same file go on using it.
struct AddedVariable
{
  std::string            name, type;
  uint64_t               value = 0; // Hash of its initial value
  std::vector <uint32_t> lines;     // Where it is used
  uint32_t               order = 0;
  std::string            flag;      // Tells whether it was initialized, if it needs one
  uint32_t               patch = 0, // The one that holds it, 0 = the one being made
                         rva   = 0;
  bool                   external = false; // Other files can use it too
};

// A function that is not in the original build, and that other files can use. They all go on using its first version, which leads to the latest.
struct AddedFunction
{
  std::string name;
  uint32_t    patch = 0, rva = 0;
};

// What an earlier patch had for one source file
struct EarlierPatch
{
  uint32_t                    sequence;
  std::string                 key;                    // Of the source file and headers it was made from
  std::map <std::string, std::string> headers;        // Those that were not as they were built, with a checksum
  std::vector <AddedVariable> variables;
  std::vector <AddedFunction> functions;
  std::vector <uint8_t>       text;                   // Of its listing
};

// Of one source file
struct Version
{
  const Object&    object;
  const DebugInfo& debug;
  const Listing&   listing;
  const Types*     precompiled;
};

struct Builder
{
  using Name = std::string_view;

  const Object &    original, &edited;
  const DebugInfo & original_debug, &edited_debug;
  const Listing &   original_listing, &edited_listing;
  const Image&      image;
  const Map&        map;
  const Map::Names& own;

  std::vector <Name>          changed;    // Functions, by their name in the new object
  std::vector <Name>          added;
  std::vector <AddedVariable> variables;
  std::vector <std::string>   warnings;
  size_t                      functions = 0, matched = 0;

  struct Place { uint32_t module, rva; }; // In Special K (0), or in an earlier patch

  std::map <std::string, Place, std::less <>> shared; // What earlier patches of other files added, for names that are not defined here

  Builder (const Version& original, const Version& edited, const Image& image, const Map& map, const Map::Names& own) :
    original (original.object), edited (edited.object), original_debug (original.debug), edited_debug (edited.debug),
    original_listing (original.listing), edited_listing (edited.listing), image (image), map (map), own (own),
    original_types (original.object, original.listing, original.precompiled), edited_types (edited.object, edited.listing, edited.precompiled) { }

  // Whether the compiler made exactly the same, in whatever order. True for most files that use a changed header.
  static bool same_code (const Object& original, const Object& edited)
  {
    const auto contents = [](const Object& object)
    {
      std::map <std::pair <Name, Name>, uint64_t> out;
      Contents                                    all { object, [](Name name) { return name; } };

      for (const Section& s : object.sections)
        if (s.kept () && ! s.parent) out [{ s.name, s.leader ? s.leader->name : Name () }] += all.of_function (s);
      return out;
    };
    return contents (original) == contents (edited);
  }

  // earlier:   patches of the same file in the running game, the last one first
  // new_state: treat state that can't be matched as new, instead of refusing
  void compare (const std::vector <EarlierPatch>& earlier, bool new_state)
  {
    for (const Symbol& y : edited.symbols)
    {
      if (! y.defined ()) continue;
      if (y.storage == IMAGE_SYM_CLASS_STATIC) edited_statics.insert (y.name);
      edited_defined.emplace (y.name, &y);
    }

    const Places places (original_listing.text, edited_listing.text);

    find_addresses   ();
    match_types      (places);
    match_names      (places, new_state);
    match_variables  (earlier, new_state);
    compare_vtables  ();
    compare_contents ();
  }

  // Something new that other files need, or will need: those only find it if this file is patched too
  bool adds_shared () const
  {
    const auto is_shared = [&](Name name)
    {
      const Symbol& y = *edited_defined.at (name);
      return y.external () && ! edited.section (y)->shared ();
    };
    return std::ranges::any_of (added, is_shared) || std::ranges::any_of (variables, [&](const AddedVariable& v) { return ! v.patch && is_shared (v.name); });
  }

  // A variable that several files can have, such as a static one in an inline function
  struct SharedVariable
  {
    Name                  name;
    std::optional <Place> place;   // Nothing if it is new
    bool                  certain; // This file had it before
    std::string           type;
  };

  std::vector <SharedVariable> shared_variables () const
  {
    std::set <Name> originals;
    for (const Symbol& y : original.symbols) if (y.defined ()) originals.insert (y.name);

    std::vector <SharedVariable> out;
    for (const auto& [name, y] : edited_defined)
      if (y->external () && is_variable (edited, *y))
        out.push_back ({ name, existing (name), kept.contains (name) || originals.contains (original_name (name)), signature (edited, edited_types, *y) });
    return out;
  }

  // Other files know better where it is
  void place_variable (Name name, Place place)
  {
    kept [name] = place;

    const auto v = std::ranges::find (variables, name, &AddedVariable::name);
    if (v != variables.end ())
    {
      v->patch = place.module;
      v->rva   = place.rva;
      if (! place.module)
      {
        variable_symbols.erase (variable_symbols.begin () + (v - variables.begin ()));
        variables       .erase (v);
      }
    }

    const auto inits = initializers (edited);
    if (const auto it = inits.find (name); it != inits.end ()) no_init.insert (it->second->name);
  }

  static bool same_type (const std::string& a, const std::string& b)
  {
    const auto size = [](const std::string& s) { return s.substr (0, s.find (':')); };
    const auto type = [](const std::string& s) { return s.substr (s.find (':')); };

    if (type_known (a) && type_known (b)) return type (a) == type (b);
    return size (a) == size (b) || size (a) == "?" || size (b) == "?";
  }

  const Symbol*  variable_symbol (size_t i)      const { return variable_symbols [i];          }
  const Section& new_function    (Name name)     const { return *new_functions.at (name);      }
  const Symbol*  defined         (Name name)     const { const auto it = edited_defined.find (name); return it != edited_defined.end () ? it->second : nullptr; }
  bool           needs_init      (Name function) const { return ! no_init.contains (function); }

  // Empty if it is new
  Name original_name (Name name) const
  {
    const auto it = renamed.find (name);
    return it != renamed.end () ? it->second : name;
  }

  // --- What Special K already has ---

  // Its address there or in an earlier patch, for a name in the new object
  std::optional <Place> existing (Name name) const
  {
    if (edited.c_name (name) == "__ImageBase") return std::nullopt;

    if (const auto it = kept.find (name); it != kept.end ()) return it->second;

    const Name old = original_name (name);
    if (old.empty ()) return std::nullopt;

    if (const auto it = address.find (old); it != address.end ())
    {
      if (unclear.contains (old))
        refuse ("%s has more than one address", readable (old).c_str ());
      return Place { 0, it->second };
    }

    if (const auto it = map.publics.find (old); it != map.publics.end () && ! edited_statics.contains (name))
      return Place { 0, it->second };

    if (const auto it = edited.weak.find (name); it != edited.weak.end () && it->second != name)
      return existing (it->second);

    if (! edited_defined.contains (name))
      if (const auto it = shared.find (name); it != shared.end ()) return it->second;

    return std::nullopt;
  }

  std::optional <uint32_t> existing_tls (Name name) const
  {
    const Name old = original_name (name);
    if (const auto it = tls_offset.find (old); it != tls_offset.end ()) return it->second;
    if (const auto it = map.publics.find (old); it != map.publics.end () && image.tls && it->second >= image.tls)
      return it->second - image.tls;
    return std::nullopt;
  }

private:
  std::unordered_map <Name, uint32_t> address;       // Everything the original object defines or uses
  std::unordered_map <Name, uint32_t> tls_offset;
  std::unordered_set <Name>           unclear;       // Names with more than one address
  std::unordered_map <Name, Name>     renamed;       // New name to original name, or empty if it is new
  std::map <std::string, std::string> local_types;   // The same for classes inside functions and lambdas
  std::unordered_set <Name>           moved;         // New, but there was something like it in another place
  std::unordered_set <Name>           unclear_flags; // No problem if it is clear which variable each belongs to
  std::unordered_set <Name>           edited_statics;
  std::unordered_map <Name, const Symbol*>  edited_defined;
  std::unordered_map <Name, const Section*> new_functions;

  std::unordered_map <Name, Place>    kept;          // Variables that an earlier patch added
  std::vector <const Symbol*>         variable_symbols;
  std::unordered_set <Name>           no_init;       // Initializers of variables that have a value already
  const Types                         original_types, edited_types;

  // --- Addresses ---

  // Static variables are in no map file. But the original object says where in each function one is used, so its
  // address can be read from that place in the linked DLL. Everything read is also compared with it, which proves
  // that the object belongs to the DLL.
  //
  // Only the object's own code counts. Of an inline function in several objects one copy was linked, and another
  // object's copy may differ. The names it uses are not static, so those are in the map file.
  void find_addresses ()
  {
    struct Work { const Section* section; uint32_t rva; };

    std::vector <Work>    work;
    std::vector <bool>    done (original.sections.size ());
    std::vector <uint8_t> linked, mask;

    for (const Section& s : original.sections)
    {
      if (! s.kept () || ! s.leader) continue;

      if (const auto it = own.find (s.leader->name); it != own.end ())
        work.push_back ({ &s, it->second });
    }

    while (! work.empty ())
    {
      const auto [section, rva] = work.back ();
      const Section& s = *section;
      work.pop_back ();

      if (done [s.number - 1]) continue;
      done [s.number - 1] = true;

      for (const Symbol* y : s.symbols)
        set_address (*y, rva + y->value);

      if (! s.raw || ! s.size) continue;

      const uint8_t* bytes = original.bytes (s);
      bool           same  = image.read (rva, s.size, linked);

      mask.assign (s.size, 0);
      for (const Reloc& r : s.relocs)
        memset (mask.data () + r.at, 1, r.size ());

      for (uint32_t i = 0; i < s.size && same && ! s.writable (); ++i)
        same = mask [i] || bytes [i] == linked [i];

      if (! same)
        refuse ("%s in the object file differs from Special K's DLL, run tools\\livepatch.bat again",
                  s.leader ? readable (s.leader->name).c_str () : std::string (s.name).c_str ());

      for (const Reloc& r : s.relocs)
      {
        const int64_t add = original.addend (s, r);
        int64_t       target;

        if (r.kind == Reloc::Relative)
          target = rva + r.at + 4 + r.after + get <int32_t> (linked.data (), r.at) - add;
        else if (r.kind == Reloc::Absolute)
          target = (r.size () == 8 ? get <uint64_t> (linked.data (), r.at) : get <uint32_t> (linked.data (), r.at)) - image.base - add;
        else if (r.kind == Reloc::Image)
          target = get <uint32_t> (linked.data (), r.at) - add;
        else if (r.kind == Reloc::Thread)
        {
          tls_offset [r.symbol->name] = (uint32_t)(get <uint32_t> (linked.data (), r.at) - add);
          continue;
        }
        else
          continue;

        const Symbol&  y  = *r.symbol;
        const Section* to = original.section (y);

        // The linker makes these up, they are not addresses in the DLL
        if (original.x86 && ! to && fixed_value (y.name)) continue;

        // Jump tables of all functions share a section, also of those that were not linked
        if (y.label () && to && to->code ()) continue;

        set_address (y, (uint32_t)target);

        if (to && to->kept () && ! y.external ())
          work.push_back ({ to, (uint32_t)(target - y.value) });
      }
    }
  }

public:
  // Of x86, for the places in a thread's own memory where these lists are
  static std::optional <uint32_t> fixed_value (Name name)
  {
    if (name == "__tls_array")   return 0x2C;
    if (name == "__except_list") return 0;
    return std::nullopt;
  }

private:
  void set_address (const Symbol& y, uint32_t rva)
  {
    if (y.label ()) return;

    const auto [it, inserted] = address.emplace (y.name, rva);
    if (! inserted && it->second != rva)
      unclear.insert (y.name);
  }

  // --- Types ---

  // Memory that is in use still has the old layout, so no class may change. A lambda is an exception: what it captured
  // is only used by its own code. If that changed it counts as a new one, and what the old one is used for goes on with the old code.
  void match_types (const Places& places)
  {
    const auto items = [](const Types& types, std::vector <const Types::Type*>& list)
    {
      std::vector <Item> out;
      for (const auto& type : types.all)
      {
        // Of the others, those with a lambda in them can't be told apart. They change only if that does.
        if (! type.line && inside_function (type.general)) continue;

        // The compiler counts lambdas from the top
        const size_t number = type.name.rfind ("<lambda_");
        out .push_back ({ type.general, "", type.line ? std::vector { type.line } : std::vector <uint32_t> (), type.closure () ? strtoul (type.name.c_str () + number + 8, nullptr, 16) : (uint32_t)list.size () });
        list.push_back (&type);
      }
      return out;
    };

    std::vector <const Types::Type*> olds, news;
    const auto                       before = items (original_types, olds), after = items (edited_types, news);
    Match                            match  = match_items (before, after, places);

    // One with a name of its own is the same one, wherever it is
    std::unordered_map <std::string_view, std::pair <std::vector <int>, std::vector <int>>> left;
    std::vector <bool>                                                                      used (olds.size ());

    for (const int i : match.before) if (i >= 0) used [i] = true;
    for (size_t i = 0; i < olds.size (); ++i) if (! used [i] && ! olds [i]->unnamed ())             left [before [i].group].first .push_back ((int)i);
    for (size_t i = 0; i < news.size (); ++i) if (match.before [i] < 0 && ! news [i]->unnamed ()) left [after  [i].group].second.push_back ((int)i);
    for (const auto& [name, both] : left)
      if (both.first.size () == 1 && both.second.size () == 1) match.before [both.second [0]] = both.first [0];

    std::string failed, failed_headers;

    for (size_t i = 0; i < news.size (); ++i)
    {
      const Types::Type &type = *news [i], *old = match.before [i] >= 0 ? olds [match.before [i]] : nullptr;

      bool same = old != nullptr;
      if (old && type.enumeration) original_types.compare_values (*old, edited_types, type, warnings);
      else if (old && original_types.layout (*old) != edited_types.layout (type))
      {
        same = false;
        if (! type.closure ()) (type.line ? failed : failed_headers) += "\n  " + Types::changed_text (*old, type);
      }

      if (inside_function (type.general) || type.closure ())
        local_types [type.name] = same ? old->name : "";
    }

    // The compiler can move a class into the precompiled header or out of it
    const auto moved_class = [&](const std::vector <const Types::Type*>& list, const std::vector <bool>& matched, const Types& mine, const Types* other, bool now)
    {
      if (! other) return;
      for (size_t i = 0; i < list.size (); ++i)
      {
        const Types::Type& type = *list [i];
        const Types::Type* same = ! matched [i] && ! type.closure () && ! type.enumeration ? other->find (type.name) : nullptr;
        if (same && mine.layout (type) != other->layout (*same))
          failed_headers += "\n  " + Types::changed_text (now ? *same : type, now ? type : *same);
      }
    };

    std::vector <bool> matched_old (olds.size ()), matched_new (news.size ());
    for (size_t i = 0; i < news.size (); ++i)
      if (match.before [i] >= 0) matched_old [match.before [i]] = matched_new [i] = true;

    moved_class (olds, matched_old, original_types, edited_types  .precompiled, false);
    moved_class (news, matched_new, edited_types,   original_types.precompiled, true);

    // Classes from headers only change if one of these is in them
    if (failed.empty ()) failed = failed_headers;
    if (! failed.empty ())
      refuse ("The members of these changed, which needs a new build:%s", failed.c_str ());
  }

  // What the original calls it: nothing if it belongs to a new class or lambda, or to one that changed
  std::optional <std::string> original_text (const std::string& name, bool& has_type) const
  {
    std::string out;
    has_type = name.find ("<lambda_") != std::string::npos; // Those in headers are not in the list, and never change

    for (size_t i = 0; i < name.size (); )
    {
      const std::pair <const std::string, std::string>* longest = nullptr;

      for (const auto& type : local_types)
      {
        const size_t end = i + type.first.size ();
        if (name [i] == type.first [0] && name.compare (i, type.first.size (), type.first) == 0 && (! longest || type.first.size () > longest->first.size ()) &&
            (type.first.ends_with ('>') || end == name.size () || ! (isalnum ((unsigned char)name [end]) || name [end] == '_')))
          longest = &type;
      }

      if (! longest) { out += name [i++]; continue; }

      has_type = true;
      if (longest->second.empty ()) return std::nullopt;

      out += longest->second;
      i   += longest->first.size ();
    }
    return out;
  }

  // --- Names ---

  // Variables are matched by where they are used first, and so is the rest, unless it belongs to a class or lambda
  void match_names (const Places& places, bool new_state)
  {
    std::vector <const Symbol*> olds, news;

    auto before = counted_names (original, original_debug, olds),
         after  = counted_names (edited,   edited_debug,   news);

    const Match           match = match_items (before, after, places);
    std::set <std::string> failed;

    for (size_t i = 0; i < news.size (); ++i)
    {
      const Name name = news [i]->name;

      // A second copy of a function or constant does no harm, but one of a variable would start over
      if (match.unclear [i] && is_variable (edited, *news [i]) && ! new_state)
      {
        if (is_flag (name)) unclear_flags.insert (name);
        else                failed.insert (readable (name));
      }

      if (match.moved [i]) moved.insert (name);
      if (match.known [i])
        renamed [name] = match.before [i] >= 0 ? olds [match.before [i]]->name : Name ();
    }
    refuse_unclear (failed);

    std::unordered_map <std::string, Name> texts; // Empty if there are several
    for (const Symbol* y : olds)
    {
      if (is_variable (original, *y)) continue;
      const auto [it, inserted] = texts.emplace (full_name (y->name), y->name);
      if (! inserted && it->second != y->name) it->second = Name ();
    }

    for (const Symbol* y : news)
    {
      if (is_variable (edited, *y)) continue;

      bool              has_type = false;
      const std::string text     = full_name (y->name);
      const auto        old      = original_text (text, has_type);
      if (! has_type) continue;

      if (old && *old == text) { renamed.erase (y->name); continue; }

      const auto it = old ? texts.find (*old) : texts.end ();
      renamed [y->name] = it != texts.end () ? it->second : Name ();
    }

    for (const auto& [name, old] : renamed)
      if (! old.empty () && old != name) ++matched;
  }

  static void refuse_unclear (const std::set <std::string>& names)
  {
    if (names.empty ()) return;

    std::string list;
    for (const auto& name : names) list += "\n  " + name;
    refuse ("Cannot tell which of these existed before, so they would start over (use --new-state to allow that):%s", list.c_str ());
  }

  static bool is_variable (const Object& object, const Symbol& y)
  {
    if (y.name.empty () || y.label () || ! y.defined ()) return false;

    const Section& s = *object.section (y);
    return s.kept () && s.writable () && ! s.name.starts_with (".tls") && y.name != s.name && ! y.name.starts_with ("??_R"); // Type information
  }

  // Everything whose name has a number in it that changes when something is added before it
  static std::vector <Item> counted_names (const Object& object, const DebugInfo& debug, std::vector <const Symbol*>& symbols)
  {
    std::vector <Item>                groups;
    std::unordered_map <Name, size_t> index;

    for (const Symbol& y : object.symbols)
    {
      if (y.name.empty () || y.label () || ! y.defined () || ! object.section (y)->kept () || index.contains (y.name) ||
          (y.name.find ("@?") == Name::npos && y.name.find ("<lambda_") == Name::npos))
        continue;

      const std::string text = full_name (y.name), general = general_name (text);
      if (general == text) continue;

      index [y.name] = symbols.size ();
      symbols.push_back (&y);
      groups .push_back ({ general, word (y.name) });
      if (y.external () && y.name.find ("<lambda_") == Name::npos) groups.back ().name = y.name;
    }

    find_uses (object, debug, index, [&](size_t i) -> Item& { return groups [i]; });
    return groups;
  }

  // What the source calls it
  static std::string word (Name name)
  {
    const std::string text = readable (name);
    const size_t      at   = text.rfind ("::");
    return at != std::string::npos ? text.substr (at + 2) : text;
  }

  // The source lines where each name is used, in the function that it belongs to if there are any
  template <typename F> static void find_uses (const Object& object, const DebugInfo& debug, const std::unordered_map <Name, size_t>& names, F&& item)
  {
    using Lines = std::map <uint32_t, uint32_t>; // With an offset
    std::unordered_map <Name, std::pair <Lines, Lines>> uses;

    for (const Section& s : object.sections)
    {
      if (! s.kept () || ! s.code () || ! s.leader) continue;

      const auto it = debug.lines.find (s.leader->name);
      if (it == debug.lines.end ()) continue;

      // As in the names of its variables
      const std::string function = without_parameters (std::string (s.leader->name));

      for (const Reloc& r : s.relocs)
      {
        if (! names.contains (r.symbol->name)) continue;

        const Line line = line_at (it->second, r.at);
        if (! line.number) continue;

        auto& [own, others] = uses [r.symbol->name];
        (line.inlined || r.symbol->name.find (std::string_view (function).substr (1)) != Name::npos ? own : others).emplace (line.number, r.at);
      }
    }

    for (const auto& [name, both] : uses)
    {
      Item& out = item (names.at (name));
      if (! both.first.empty ()) out.name = { };

      for (const auto& [line, offset] : both.first.empty () ? both.second : both.first)
        out.lines.push_back (line), out.order = offset;
    }
  }

  static Line line_at (const std::vector <Line>& lines, uint32_t offset)
  {
    const auto next = std::upper_bound (lines.begin (), lines.end (), offset, [](uint32_t at, const Line& l) { return at < l.offset; });
    return next != lines.begin () ? *std::prev (next) : Line { };
  }

  // The variable of a "dynamic atexit destructor", which is registered right after it was initialized
  static Name destroyed_by (Name destructor, const std::set <Name>& variables)
  {
    // The same name in the end, only the numbers that stand for repeated parts can differ
    std::string            text  = readable (destructor);
    const std::string_view start = "`dynamic atexit destructor for '", end = "''";

    const size_t at = text.rfind (start);
    if (at == std::string::npos || ! text.ends_with (end)) return Name ();
    text = text.substr (0, at) + text.substr (at + start.size (), text.size () - at - start.size () - end.size ());

    const std::string name = text.substr (text.rfind ("::") + 2);
    Name              found;
    for (const Name variable : variables)
    {
      if (variable.find (name) == Name::npos || readable (variable) != text) continue;
      if (! found.empty ()) return Name ();
      found = variable;
    }
    return found;
  }

  // A static variable that takes code to initialize has a flag for whether that ran. The variables that each may belong to:
  static std::map <Name, std::set <Name>> find_flags (const Object& object, const DebugInfo& debug, const std::vector <uint8_t>& source)
  {
    std::map <Name, std::set <Name>> out;
    std::map <Name, uint32_t>        lines; // Where they are declared
    std::map <Name, Name>            certain;

    std::set <Name> variables;
    for (const Symbol& y : object.symbols)
      if (is_variable (object, y) && ! is_flag (y.name)) variables.insert (y.name);

    for (const Section& s : object.sections)
    {
      if (! s.kept () || ! s.code ()) continue;

      // The code that initializes it is between these two calls, but blocks of a function can be in any order
      std::map <Name, std::set <Name>> open;
      std::vector <Name>               order;
      Name                             flag, variable, destroyed;

      for (const Reloc& r : s.relocs)
      {
        const Name name = r.symbol->name, c_name = object.c_name (name);

        if (c_name == "_Init_thread_header" && ! flag.empty ())
        {
          open [flag];
          order.push_back (flag);
          out [flag];

          const auto it = s.leader ? debug.lines.find (s.leader->name) : debug.lines.end ();
          if (it != debug.lines.end ()) lines.emplace (flag, line_at (it->second, r.at).number);
        }
        else if (c_name == "_Init_thread_footer" && ! flag.empty ())
        {
          const auto it = open.find (flag);

          if      (! destroyed.empty () && belongs_to (flag, destroyed)) certain [flag] = destroyed;
          else if (it != open.end ())                                    out [flag].merge (it->second);
          else if (! variable.empty () && belongs_to (flag, variable))   out [flag].insert (variable);

          open.erase (flag);
          std::erase (order, flag);
          destroyed = Name ();
        }
        else if (is_flag (name))             flag      = name;
        else if (name.starts_with ("??__F")) destroyed = destroyed_by (name, variables);
        else if (variables.contains (name))
        {
          variable = name;
          if (! order.empty () && belongs_to (order.back (), name)) open [order.back ()].insert (name);
        }
      }
    }

    for (const auto& [flag, variable] : certain) out [flag] = { variable };

    // Sometimes its address was loaded before that. Then it can be any variable in the same braces.
    for (auto& [flag, list] : out)
      if (list.empty ())
        for (const Name variable : variables)
          if (belongs_to (flag, variable)) list.insert (variable);

    // That code can use other variables too, but those have their own flag
    for (bool again = true; again; )
    {
      again = false;
      for (const auto& [flag, known] : out)
      {
        if (known.size () != 1) continue;
        for (auto& [other, list] : out)
          if (other != flag && list.size () > 1 && list.erase (*known.begin ())) again = true;
      }
    }

    // Or none, as in "static int a = 1; static int b = a + f ();". The one that is declared comes first in the source.
    const auto text = split_lines (source);
    for (auto& [flag, list] : out)
    {
      const auto line = lines.find (flag);
      if (list.size () < 2 || line == lines.end () || ! line->second) continue;

      for (size_t i = line->second - 1; i < min (text.size (), line->second + 9); ++i)
      {
        std::map <size_t, Name> found;
        for (const Name variable : list)
          found.emplace (find_word (text [i], word (variable)), variable);

        const auto [at, first] = *found.begin ();
        if (at == std::string_view::npos) continue;
        list = { first };
        break;
      }
    }

    return out;
  }

  // The flag of a variable, if that is certain. The compiler can leave out a variable and keep its flag, and then what its
  // initial value was made from would seem to have two.
  static Name flag_of (Name variable, const std::map <Name, std::set <Name>>& flags)
  {
    Name found;
    for (const auto& [flag, variables] : flags)
    {
      if (! variables.contains (variable)) continue;
      if (! found.empty () || variables.size () > 1) return Name ();
      found = flag;
    }
    return found;
  }

  static size_t find_word (std::string_view text, const std::string& word)
  {
    const auto part = [&](size_t i) { return i < text.size () && (isalnum ((unsigned char)text [i]) || text [i] == '_'); };

    size_t at = 0;
    while ((at = text.find (word, at)) != std::string_view::npos && ((at && part (at - 1)) || part (at + word.size ()))) ++at;
    return at;
  }

  static bool is_flag (Name name) { return name.starts_with ("?$TSS"); }

  // In the same function and braces
  static bool belongs_to (Name flag, Name variable)
  {
    const auto after_name = [](Name name) { return name.substr (min (name.find ('@') + 1, name.size ())); };

    flag = after_name (flag);
    flag.remove_suffix (min (flag.size (), 3)); // Its type, int
    return after_name (variable).starts_with (flag);
  }

  // --- Variables ---

  // Every variable is one that the original has, one that an earlier patch added, or new
  void match_variables (const std::vector <EarlierPatch>& earlier, bool new_state)
  {
    enum State { New, Original, Kept };
    struct Variable { const Symbol* symbol; std::string text; Item item; AddedVariable added; State state = New; const char* lost = nullptr; };

    std::vector <Variable>            all;
    std::unordered_map <Name, size_t> index;

    for (const Symbol& y : edited.symbols)
      if (is_variable (edited, y) && index.emplace (y.name, all.size ()).second)
        all.push_back ({ &y, full_name (y.name) });

    find_uses (edited, edited_debug, index, [&](size_t i) -> Item& { return all [i].item; });

    std::unordered_map <Name, const Symbol*> olds;
    for (const Symbol& y : original.symbols)
      if (is_variable (original, y)) olds.emplace (y.name, &y);

    const auto edited_inits = initializers (edited), original_inits = initializers (original);
    const auto edited_flags = find_flags (edited, edited_debug, edited_listing.text), original_flags = find_flags (original, original_debug, original_listing.text);

    const auto init = [](const auto& inits, Name name) -> const Symbol*
    {
      const auto it = inits.find (name);
      return it != inits.end () ? it->second : nullptr;
    };

    const auto value = [](Contents& contents, const Symbol& y, const Symbol* init)
    {
      uint64_t h = contents.of (y);
      if (init) Contents::mix (h, contents.of_function (*contents.object.section (*init)));
      return h;
    };

    Contents plain { edited, [](Name name) { return name; } };

    for (Variable& v : all)
    {
      const Name name = v.symbol->name;

      v.item.group  = general_name (v.text);
      v.item.word   = word (name);
      v.added       = { std::string (name), signature (edited, edited_types, *v.symbol), value (plain, *v.symbol, init (edited_inits, name)), v.item.lines, v.item.order };
      v.added.external = v.symbol->external ();
      if (! existing (name))
      {
        if (olds.contains (original_name (name)))
          refuse ("Cannot find %s in Special K", readable (name).c_str ());
        if (moved.contains (name)) v.lost = "it is used in another place than before";
        continue;
      }

      v.state        = Original;
      const auto old = olds.find (original_name (name));
      if (old == olds.end ()) continue;

      if (! same_type (signature (original, original_types, *old->second), v.added.type))
        refuse ("The type of %s changed, which needs a new build", readable (name).c_str ());

      if (value (original_contents, *old->second, init (original_inits, old->second->name)) != value (edited_contents, *v.symbol, init (edited_inits, name)))
        warnings.push_back (readable (name) + ": the new initial value is ignored, it keeps its current value");
    }

    std::set <std::string>                    failed;
    std::unordered_map <Name, AddedVariable> kept_flags; // By variable

    for (const EarlierPatch& patch : earlier)
    {
      const Places       places (patch.text, edited_listing.text);
      std::vector <Item> before, after;
      std::vector <int>  list;

      for (const auto& old : patch.variables)
        before.push_back ({ general_name (full_name (old.name)), word (old.name), old.lines, old.order });

      for (size_t i = 0; i < all.size (); ++i)
        if (all [i].state == New) list.push_back ((int)i), after.push_back (all [i].item);

      const Match match = match_items (before, after, places);

      for (size_t i = 0; i < list.size (); ++i)
      {
        Variable&  v    = all [list [i]];
        const Name name = v.symbol->name;

        // Outside of functions, the name says it all
        int which = match.before [i];
        if (! inside_function (after [i].group))
        {
          const auto same = std::find_if (patch.variables.begin (), patch.variables.end (), [&](const AddedVariable& old) { return old.name == name; });
          which = same != patch.variables.end () ? (int)(same - patch.variables.begin ()) : -1;
        }
        else if (match.unclear [i] && &patch == &earlier.front () && ! new_state)
        {
          if (is_flag (name)) unclear_flags.insert (name);
          else                failed.insert (readable (name));
        }

        if (which < 0)
        {
          if (match.moved [i] && ! v.lost) v.lost = "it is used in another place than before";
          continue;
        }

        const AddedVariable& old = patch.variables [which];
        if (! same_type (old.type, v.added.type))
        {
          if (! v.lost) v.lost = "its type changed";
          continue;
        }

        if (old.value != v.added.value)
          warnings.push_back (readable (name) + ": the new initial value is ignored, it keeps its current value");

        kept [name]   = { old.patch, old.rva };
        v.state       = Kept;
        if (! type_known (v.added.type)) v.added.type = old.type;
        v.added.patch = old.patch;
        v.added.rva   = old.rva;

        const auto flag = std::ranges::find (patch.variables, old.flag, &AddedVariable::name);
        if (! old.flag.empty () && flag != patch.variables.end ()) kept_flags [name] = *flag;
      }
    }
    refuse_unclear (failed);

    // A new variable needs a new flag, or it is never initialized. An old one needs its own, or that happens again.
    for (Variable& flag : all)
    {
      if (! is_flag (flag.symbol->name)) continue;

      const Name              name = flag.symbol->name;
      std::vector <Variable*> guarded;
      if (const auto it = edited_flags.find (name); it != edited_flags.end ())
        for (const Name variable : it->second) guarded.push_back (&all [index.at (variable)]);

      Variable* const owner = guarded.size () == 1 && flag_of (guarded [0]->symbol->name, edited_flags) == name ? guarded [0] : nullptr;
      if (owner) owner->added.flag = name;

      const auto set = [&](State state)
      {
        unclear_flags.erase (name);
        flag.state       = state;
        flag.added.patch = flag.added.rva = 0;
        kept.erase (name);
      };

      if (std::ranges::any_of (guarded, [](const Variable* v) { return v->state == New; }))
      {
        set (New);
        renamed [name] = Name ();
      }
      else if (owner && owner->state == Original)
      {
        const Name old = flag_of (original_name (owner->symbol->name), original_flags);
        if (! old.empty ())
        {
          set (Original);
          renamed [name] = old;
        }
      }
      else if (owner)
      {
        const auto old = kept_flags.find (owner->symbol->name);
        if (old != kept_flags.end ())
        {
          set (Kept);
          kept [name]      = { old->second.patch, old->second.rva };
          flag.added.patch = old->second.patch;
          flag.added.rva   = old->second.rva;
        }
      }

      else if (flag.state != New && std::ranges::any_of (all, [&](const Variable& v) { return v.state == New && ! is_flag (v.symbol->name) &&
                                                                 belongs_to (name, v.symbol->name) && flag_of (v.symbol->name, edited_flags).empty (); }))
      {
        // It could belong to a new one
        if (new_state) set (New), renamed [name] = Name ();
        else           unclear_flags.insert (name);
      }

      if (unclear_flags.contains (name)) refuse_unclear ({ readable (name) });

      if (flag.state == New)
        for (const Variable* v : guarded)
          if (v->state != New) warnings.push_back (readable (v->symbol->name) + ": may start over, because it is initialized in another way");
    }

    // Two can't be the same one
    std::set <Name>                         originals;
    std::set <std::pair <uint32_t, uint32_t>> places;
    for (const Variable& v : all)
      if (v.state == Original ? ! originals.insert (original_name (v.symbol->name)).second : v.state == Kept && ! places.emplace (v.added.patch, v.added.rva).second)
        refuse ("Cannot tell what %s was before, please report this", readable (v.symbol->name).c_str ());

    // The type is part of the name, except for the members of a class
    std::set <std::string> gone;
    for (const auto& [name, y] : olds) gone.insert (general_name (readable (name)));
    for (const EarlierPatch& patch : earlier)
      for (const auto& old : patch.variables) gone.insert (general_name (readable (old.name)));
    for (const Variable& v : all)
      if (v.state != New) gone.erase (general_name (readable (v.symbol->name)));

    for (const Variable& v : all)
    {
      if (v.state != New)
      {
        if (const Symbol* f = init (edited_inits, v.symbol->name)) no_init.insert (f->name);
      }
      else if (! is_flag (v.symbol->name))
      {
        const char* why = v.lost ? v.lost : gone.contains (general_name (readable (v.symbol->name))) ? "its type changed" : nullptr;
        if (why) warnings.push_back (readable (v.symbol->name) + ": starts over, because " + why);
      }

      if (v.state == Original) continue;

      variables       .push_back (v.added);
      variable_symbols.push_back (v.symbol);
    }
  }

  // The compiler leaves some variables out of the debug information. Which ones can change with every edit.
  static bool type_known (const std::string& signature) { return ! signature.ends_with (": "); }

  // The size is for those without a type, and only known if nothing else is in the same section
  static std::string signature (const Object& object, const Types& types, const Symbol& y)
  {
    const Section& s     = *object.section (y);
    const bool     alone = std::ranges::all_of (s.symbols, [&](const Symbol* other) { return other->value == y.value; });
    return (alone ? std::to_string (s.size) : "?") + ": " + types.signature (y.name);
  }

  // The function that sets the initial value of each variable, if that takes one
  static std::unordered_map <Name, const Symbol*> initializers (const Object& object)
  {
    std::set <Name> names;
    for (const Symbol& y : object.symbols)
      if (is_variable (object, y)) names.insert (y.name);

    std::unordered_map <Name, const Symbol*> out;
    for (const Symbol& y : object.symbols)
    {
      const Name start = "??__E", end = "YAXXZ";
      if (! y.name.starts_with (start) || ! y.name.ends_with (end) || ! y.defined ()) continue;

      // Either its complete name, or the start of it
      const Name  inner  = y.name.substr (start.size (), y.name.size () - start.size () - end.size ());
      std::string prefix = inner.starts_with ('?') ? std::string (inner.substr (0, inner.size () - 2)) : "?" + std::string (inner);

      const auto it = names.lower_bound (prefix);
      if (it != names.end () && it->starts_with (prefix)) out [*it] = &y;
    }
    return out;
  }

  // --- Changes ---

  // Of a section and what it refers to. Constants count by what they contain, everything else by name.
  struct Contents
  {
    const Object&                           object;
    std::function <Name (Name)>             rename;
    std::unordered_map <uint64_t, uint64_t> known = { };

    static void mix (uint64_t& h, uint64_t value)
    {
      h ^= value;
      h *= 0x9E3779B97F4A7C15ull;
      h ^= h >> 29;
      h *= 0xBF58476D1CE4E5B9ull;
      h ^= h >> 32;
    }

    static void mix (uint64_t& h, const void* data, size_t size)
    {
      const uint8_t* p = (const uint8_t*)data;
      for (; size >= 8; p += 8, size -= 8) mix (h, get <uint64_t> (p));
      uint64_t rest = 0;
      memcpy (&rest, p, size);
      mix (h, rest | (uint64_t)size << 60);
    }

    // Several things can share a section, such as the jump tables of all functions. Then only one of them counts.
    uint64_t of (const Symbol& y)
    {
      const Section& s     = *object.section (y);
      uint32_t       start = 0, end = s.size;

      if (! (s.flags & IMAGE_SCN_LNK_COMDAT) && y.name != s.name)
      {
        start = y.value;
        for (const Symbol* other : s.symbols)
          if (other->value > start) end = min (end, other->value);

        // The space up to the next one is not part of it
        uint32_t used = start;
        for (const Reloc& r : s.relocs)
          if (r.at >= start && r.at < end) used = max (used, min (r.at + 8, end));
        while (end > used && (! s.raw || ! object.bytes (s) [end - 1])) --end;
      }
      return of (s, start, end);
    }

    uint64_t of (const Section& s) { return of (s, 0, s.size); }

    uint64_t of (const Section& s, uint32_t start, uint32_t end)
    {
      const uint64_t key            = (uint64_t)s.number << 32 | start;
      const auto     [it, inserted] = known.emplace (key, 0);
      if (! inserted) return it->second;

      uint64_t h = 0x51CEB00C;
      mix (h, end - start);
      if (s.raw) mix (h, object.bytes (s) + start, end - start);

      for (const Reloc& r : s.relocs)
      {
        if (r.at < start || r.at >= end) continue;

        const Symbol&  y  = *r.symbol;
        const Section* to = object.section (y);

        mix (h, (r.at - start) | (uint64_t)r.type << 32);

        if (to && to->number == s.number)
          mix (h, y.value - start);
        else if (to && to->code () && y.label ())
        {
          // Handlers have the function that they belong to in their name
          const Section* owner = to;
          while (owner->parent) owner = &object.sections [owner->parent - 1];

          mix (h, y.value);
          mix (h, owner->leader ? rename (owner->leader->name) : Name ());
        }
        else if (to && to->constant () && ! y.name.starts_with ("??_R")) // Type information refers to itself
        {
          if (to->flags & IMAGE_SCN_LNK_COMDAT) mix (h, y.value);
          mix (h, of (y));
        }
        else
          mix (h, rename (y.name).empty () ? y.name : rename (y.name));
      }
      return known [key] = h;
    }

    void mix (uint64_t& h, Name name) { mix (h, name.data (), name.size ()); }

    // With its exception handlers and unwind data
    uint64_t of_function (const Section& s)
    {
      uint64_t h = of (s);
      for (const int32_t child : s.children)
      {
        const Section& c = object.sections [child - 1];
        if (c.kept ()) mix (h, of_function (c));
      }
      return h;
    }
  };

  Contents original_contents { original, [ ](Name name) { return name; } },
           edited_contents   { edited,   [&](Name name) { return original_name (name); } };

  static bool is_function (const Section& s)
  {
    return s.kept () && s.code () && s.leader && s.name != ".text$x" && s.name != ".text$di";
  }

  void compare_contents ()
  {
    std::unordered_map <Name, const Section*> olds;
    for (const Section& s : original.sections)
      if (s.kept () && s.leader) olds [s.leader->name] = &s;

    for (const Section& s : edited.sections)
    {
      if (! s.kept () || ! s.leader || s.leader->label ()) continue;

      const Name name = s.leader->name, old_name = original_name (name);
      const auto old  = olds.find (old_name);

      if (is_function (s))
      {
        ++functions;
        new_functions [name] = &s;

        if (old == olds.end ())
        {
          // One from a changed header may not be what Special K has. The files that had it before tell the others.
          if (s.shared () && edited_debug.lines.contains (name) && ! renamed.contains (name)) renamed [name] = Name ();
          if (! existing (name)) added.push_back (name);
        }
        else if (original_contents.of_function (*old->second) != edited_contents.of_function (s))
        {
          if (existing (name))
            changed.push_back (name);
          else
            refuse ("Cannot find %s in Special K's DLL", readable (name).c_str ());
        }
      }
    }
  }

  // Existing objects would still have the old table
  void compare_vtables ()
  {
    std::unordered_map <Name, std::vector <Name>> tables;

    const auto entries = [&](const Object& object, const Symbol& y, bool rename)
    {
      std::vector <Name> list;
      for (const Reloc& r : object.section (y)->relocs)
        if (r.at >= y.value) list.push_back (rename ? original_name (r.symbol->name) : r.symbol->name);
      return list;
    };

    const auto each = [](const Object& object, auto&& f)
    {
      for (const Symbol& y : object.symbols)
        if (y.name.starts_with ("??_7") && y.defined () && object.section (y)->kept ()) f (y);
    };

    each (original, [&](const Symbol& y) { tables [y.name] = entries (original, y, false); });
    each (edited,   [&](const Symbol& y)
    {
      const auto it = tables.find (original_name (y.name));
      if (it != tables.end () && it->second != entries (edited, y, true))
        refuse ("The virtual functions of %s changed, which needs a new build", readable (y.name).c_str ());
    });
  }
};
