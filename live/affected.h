// Which files an edited header can change, so that the others need not be compiled.
//
// C++ can only use something by its name, or by the name of something whose declaration leads to it. So each header is split
// into its declarations, and those that differ give the first names. Every declaration that mentions one of these adds its own,
// until there are no more. A source file without any of them is the same as before.
//
// Some things work without a name, such as operators, constructors and variables that are initialized at start-up. For those,
// what they belong to counts. Where that can't be told either, all files are compiled.
#pragma once

#include "build.h"

#include <deque>

class Affected
{
public:
  std::string all;                           // Why every file has to be compiled, if so

  // The same as long as only comments and the space between the words change
  static std::string checksum (const std::vector <uint8_t>& text)
  {
    const Tokens         tokens (text);
    std::vector <uint8_t> all;
    const auto           add = [&](const Token& token) { all.insert (all.end (), token.text.begin (), token.text.end ()); all.push_back (0); };

    for (const Token& token : tokens.list)
    {
      add (token);
      if (token.kind != Token::Directive) continue;
      std::ranges::for_each (tokens.directives [token.number], add);
      all.push_back ('\n');
    }
    return sha256 (all);
  }

  explicit Affected (const Sources& sources)
  {
    std::set <std::wstring> included;
    for (const auto& [_, source] : sources.all) included.insert (source.headers.begin (), source.headers.end ());

    for (const std::wstring& name : included)
    {
      const auto edited = sources.edited.find (name);
      if (edited != sources.edited.end ())
      {
        const Header& before = *headers.emplace_back (parse (name, edited->second.original.empty () ? std::vector <uint8_t> () : read_file (edited->second.original)));
        const Header& after  = *headers.emplace_back (parse (name, edited->second.text ()));
        compare (before, after);
      }
      // One that was new, and that is gone again, is still in the list of what used it
      else if (fs::exists (sources.build.checkout / name))
        headers.push_back (parse (name, read_file (sources.build.checkout / name)));
    }
    spread ();
  }

  bool same = true;                          // Only comments and the space between the words changed

  // Its own text has to be the same as before
  bool reaches (const Sources& sources, const Source& source) const
  {
    if (! all.empty ()) return true;
    if (std::ranges::any_of (initialized, [&](const std::wstring& name) { return source.headers.contains (name); })) return true;
    if (names.empty () && methods.empty ()) return false;

    const auto   text   = read_file (sources.build.checkout / source.name);
    const Tokens tokens (text);

    std::vector <const std::vector <Token>*> parts = { &tokens.list };
    for (const auto& directive : tokens.directives)
      if (! directive.empty () && directive [0].text != "include") parts.push_back (&directive);

    const auto any_word = [&](auto&& f)
    {
      return std::ranges::any_of (parts, [&](const auto* part) { return has_word (*part, f); });
    };

    if (any_word ([&](std::string_view name) { return names.contains (name); })) return true;

    // It can have macros of its own that glue names together
    Pieces pieces;
    bool   glues = false;
    for (const auto* part : parts) glues |= find_pieces (*part, pieces);
    if (glues)
    {
      for (const auto* part : parts) add_pieces (*part, pieces);
      if (any_glued (pieces)) return true;
    }

    // Methods, for those that can get at something of their class
    std::map <std::string_view, bool> classes;
    return any_word ([&](std::string_view name)
    {
      const auto it = methods.find (name);
      return it != methods.end () && std::ranges::any_of (it->second, [&](std::string_view owner)
      {
        const auto [known, inserted] = classes.emplace (owner, false);
        if (inserted) known->second = any_word ([&](std::string_view other) { return leading_to.at (owner).contains (other); });
        return known->second;
      });
    });
  }

private:
  struct Token
  {
    enum Kind : uint8_t { Word, Text, Sign, Directive } kind;
    std::string_view text;
    size_t           number = 0;             // Of the directive

    bool operator== (const Token& other) const { return kind == other.kind && text == other.text; }
  };

  // Without comments and the space between them
  struct Tokens
  {
    std::vector <Token>               list;
    std::vector <std::vector <Token>> directives;

    explicit Tokens (const std::vector <uint8_t>& bytes)
    {
      const std::string_view s ((const char*)bytes.data (), bytes.size ());
      bool                   start = true;   // Of a line
      int                    off   = 0;      // Inside of "#if 0"

      for (size_t i = 0; i < s.size (); )
      {
        if (s [i] == '\n') { start = true; ++i; continue; }
        if (skip (s, i)) continue;

        if (s [i] == '#' && start)
        {
          std::vector <Token>& line = directives.emplace_back ();
          for (++i; i < s.size () && s [i] != '\n'; )
            if (! skip (s, i)) line.push_back (next (s, i));

          // "A(x)", not "A (x)"
          if (line.size () > 2 && line [0].text == "define" && line [2].text.data () == line [1].text.data () + line [1].text.size () && line [2].text == "(")
            line.push_back ({ Token::Sign, "()" });

          const std::string_view word = line.empty () ? "" : line [0].text;
          if      (off && word.starts_with ("if"))            ++off;
          else if (off && word == "endif")                    --off;
          else if (off == 1 && word.starts_with ("el"))       off = 0;
          else if (! off && word == "if" && line.size () == 2 && line [1].text == "0") off = 1;
          else if (off) { directives.pop_back (); continue; }

          if (off > 1 || (off == 1 && word != "if")) { directives.pop_back (); continue; }
          list.push_back ({ Token::Directive, "#", directives.size () - 1 });
          continue;
        }
        start = false;
        if (const Token token = next (s, i); ! off) list.push_back (token);
      }
    }

  private:
    // Space, comments, and the end of a line that goes on
    static bool skip (std::string_view s, size_t& i)
    {
      const char c = s [i], d = i + 1 < s.size () ? s [i + 1] : '\0';

      if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v' || (uint8_t)c == 0xEF || (uint8_t)c == 0xBB || (uint8_t)c == 0xBF) { ++i; return true; }
      if (c == '\\' && (d == '\n' || (d == '\r' && i + 2 < s.size () && s [i + 2] == '\n'))) { i += d == '\n' ? 2 : 3; return true; }
      if (c == '/' && d == '/')
      {
        while (i < s.size () && s [i] != '\n')
        {
          if (s [i] == '\\' && skip (s, i)) continue;
          ++i;
        }
        return true;
      }
      if (c == '/' && d == '*') { i = min (s.find ("*/", i + 2), s.size () - 2) + 2; return true; }
      return false;
    }

    static bool letter (char c) { return isalnum ((unsigned char)c) || c == '_' || c == '$'; }

    static size_t quoted (std::string_view s, size_t i)
    {
      const char quote = s [i];
      for (++i; i < s.size () && s [i] != quote && s [i] != '\n'; ++i)
        if (s [i] == '\\') i += s.substr (i + 1, 2) == "\r\n" ? 2 : 1;

      // Not the end of the line, if that comes first: "#error can't"
      return min (i + (i < s.size () && s [i] == quote), s.size ());
    }

    static Token next (std::string_view s, size_t& i)
    {
      const size_t from = i;
      const auto   done = [&](Token::Kind kind) { return Token { kind, s.substr (from, i - from) }; };

      if (isdigit ((unsigned char)s [i]) || (s [i] == '.' && i + 1 < s.size () && isdigit ((unsigned char)s [i + 1])))
      {
        while (i < s.size () && (letter (s [i]) || s [i] == '.' || (s [i] == '\'' && i + 1 < s.size () && letter (s [i + 1])) ||
                                 ((s [i] == '+' || s [i] == '-') && strchr ("eEpP", s [i - 1]) && ! s.substr (from, 2).starts_with ("0x")))) ++i;
        return done (Token::Text);
      }

      if (letter (s [i]))
      {
        while (i < s.size () && letter (s [i])) ++i;
        const std::string_view word = s.substr (from, i - from);

        if (i < s.size () && (s [i] == '"' || s [i] == '\''))
        {
          if (word == "R" || word == "LR" || word == "uR" || word == "UR" || word == "u8R")
          {
            const size_t      open = min (s.find ('(', i), s.size ());
            const std::string end  = ")" + std::string (s.substr (i + 1, open - i - 1)) + "\"";
            i = min (s.find (end, open), s.size () - end.size ()) + end.size ();
            return done (Token::Text);
          }
          if (word == "L" || word == "u" || word == "U" || word == "u8") { i = quoted (s, i); return done (Token::Text); }
        }
        return done (Token::Word);
      }

      if (s [i] == '"' || s [i] == '\'') { i = quoted (s, i); return done (Token::Text); }

      i += s.substr (i, 2) == "::" || s.substr (i, 2) == "->" || s.substr (i, 2) == "##" ? 2 : 1;
      return done (Token::Sign);
    }
  };

  template <typename F> static bool has_word (const std::vector <Token>& tokens, F&& f)
  {
    return std::ranges::any_of (tokens, [&](const Token& t) { return t.kind == Token::Word && f (t.text); });
  }

  // One declaration
  struct Chunk
  {
    std::vector <Token>            tokens;
    size_t                         place     = 0;     // The namespaces and classes around it
    std::vector <std::string_view> names;             // What it declares
    std::vector <std::string_view> implicit;          // It is used through any of these
    std::vector <std::string_view> owner;             // The class it is in
    std::string_view               call;              // A macro that makes the whole declaration
    std::vector <std::string_view> methods;           // These are only used by their name, on something of that class
    size_t                         head      = 0;     // How many tokens are in front of its body. Its own name in there is no use of it
    size_t                         result    = 0;     // How many are in front of the parameters of a function: all that others can get from it
    const char*                    unclear   = nullptr; // Why what it declares can't be told
    bool                           code      = false; // Every file that includes it has code for it, used or not
    bool                           macro     = false;
    bool                           aside     = false; // It leads to nothing, such as an enumeration
    bool                           condition = false; // Or another directive

    template <typename F> void each_use (F&& f) const
    {
      for (size_t i = 0; i < tokens.size (); ++i)
        if (tokens [i].kind == Token::Word && (i >= head || (! std::ranges::count (names, tokens [i].text) && ! std::ranges::count (methods, tokens [i].text)))) f (tokens [i].text);
    }

    bool operator== (const Chunk& other) const { return place == other.place && tokens == other.tokens; }
  };

  struct Header
  {
    std::wstring          name;
    std::vector <uint8_t> text;
    std::vector <Chunk>   chunks;
    bool                  library = false;   // Of others, and nothing in it is about Special K
    std::deque <std::string> made;           // Names that are written nowhere
  };

  std::vector <std::shared_ptr <const Header>> headers; // Two of each that was edited

  // What the edit leads to
  std::set <std::string_view> names;
  std::map <std::string_view, std::set <std::string_view>> methods; // And the classes that they are in
  std::set <std::string_view> macros;        // Those that have another value
  std::set <std::wstring>     initialized;   // Headers with code for all files that include them

  using Words = std::vector <std::string_view>;

  void need_all (const std::string& why) { if (all.empty ()) all = why; }

  static std::shared_ptr <const Header> parse (const std::wstring& name, std::vector <uint8_t> text)
  {
    const auto header = std::make_shared <Header> (name, std::move (text));
    Parser (*header).run ();
    return header;
  }

  // --- Declarations ---

  class Parser
  {
    Header&              header;
    const Tokens         file;
    const std::vector <Token>& t;
    std::vector <size_t> match;              // Of each opening bracket. 0 if it has none

    struct Scope { size_t place = 0; bool in_class = false; Words owner; bool special = false; };

  public:
    explicit Parser (Header& header) : header (header), file (header.text), t (file.list), match (t.size ()) { }

    void run ()
    {
      const auto ours = [](std::string_view name) { return own_name (name) || name == "SpecialK"; };
      header.library  = header.name.find (L"\\specialk\\") == std::wstring::npos && ! header.name.starts_with (L"src\\") && ! has_word (t, ours) &&
                        std::ranges::none_of (file.directives, [&](const auto& line) { return has_word (line, ours); });
      find_brackets ();
      scope (0, t.size (), { });
    }

  private:
    // The branches of an #if can each open the same one
    void find_brackets ()
    {
      std::vector <size_t>               open;
      std::vector <std::vector <size_t>> saved;

      for (size_t i = 0; i < t.size (); ++i)
      {
        if (t [i].kind == Token::Directive)
        {
          const auto&            line = file.directives [t [i].number];
          const std::string_view word = line.empty () ? "" : line [0].text;
          if      (word.starts_with ("if"))                      saved.push_back (open);
          else if (word.starts_with ("el") && ! saved.empty ()) open = saved.back ();
          else if (word == "endif"          && ! saved.empty ()) saved.pop_back ();
        }
        // "SL_STRUCT_END ()"
        if (word (i) && t [i].text.ends_with ("_STRUCT_END") && ! open.empty () && sign (open.back (), ")")) match [open.back ()] = i, open.pop_back ();
        if (t [i].kind != Token::Sign) continue;

        const char c = t [i].text [0];
        if (c == '{' || c == '(' || c == '[') open.push_back (i);
        else if (c == '}' || c == ')' || c == ']')
        {
          const char from = c == '}' ? '{' : c == ')' ? '(' : '[';
          if (open.empty () || (t [open.back ()].text [0] != from && ! (c == '}' && sign (open.back (), ")")))) continue;

          const size_t opened = open.back ();
          match [opened] = i;
          open.pop_back ();
          if (c == ')' && opened && opens_struct (opened - 1) && ! sign (i + 1, ";")) open.push_back (i); // As if this was its brace
        }
      }
    }

    // "SL_STRUCT (name, ...)", whose brace is in the macro
    bool opens_struct (size_t i) const
    {
      return word (i) && t [i].text.find ("_STRUCT") != std::string_view::npos && ! t [i].text.ends_with ("_END") && sign (i + 1, "(") && word (i + 2);
    }

    bool sign (size_t i, const char* text) const { return i < t.size () && t [i].kind == Token::Sign && t [i].text == text; }
    bool word (size_t i, const char* text) const { return i < t.size () && t [i].kind == Token::Word && t [i].text == text; }
    bool word (size_t i)                   const { return i < t.size () && t [i].kind == Token::Word; }

    static bool any (std::string_view text, std::initializer_list <const char*> list) { return std::ranges::any_of (list, [&](const char* s) { return text == s; }); }

    static bool keyword (std::string_view w)
    {
      static const std::unordered_set <std::string_view> list = {
        "alignas", "alignof", "auto", "bool", "break", "case", "catch", "char", "char16_t", "char32_t", "char8_t", "class", "concept", "const", "const_cast", "consteval", "constexpr", "constinit",
        "continue", "decltype", "default", "delete", "do", "double", "dynamic_cast", "else", "enum", "explicit", "extern", "false", "final", "float", "for", "friend", "goto", "if", "inline", "int",
        "long", "mutable", "namespace", "new", "noexcept", "nullptr", "operator", "override", "private", "protected", "public", "register", "reinterpret_cast", "requires", "return", "short",
        "signed", "sizeof", "static", "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union",
        "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "interface", "__declspec", "_declspec", "__forceinline", "__inline", "__cdecl", "__stdcall", "__fastcall", "__thiscall", "__vectorcall", "__int64",
        "__int8", "__int16", "__int32", "__pragma", "__attribute__", "__restrict", "__unaligned", "__ptr64", "__ptr32", "__try", "__except", "__finally", "and", "or", "not" };
      return list.contains (w);
    }

    // "_Success_ (return != 0)", for tools that check the code
    static bool annotation (std::string_view w) { return (w.size () > 2 && w.starts_with ('_') && w.ends_with ('_')) || w.starts_with ("DECLSPEC_"); }

    size_t place_of (const Scope& in, size_t from, size_t to) const
    {
      size_t h = in.place * 31 + 17;
      for (size_t i = from; i < to; ++i) h = h * 1000003 ^ std::hash <std::string_view> () (t [i].text);
      return h;
    }

    static bool is_macro (const std::vector <Token>& line) { return line.size () > 1 && (line [0].text == "define" || line [0].text == "undef"); }

    std::vector <size_t> inner; // Macros in other declarations

    Chunk& add_directive (const Scope& in, size_t at)
    {
      Chunk& chunk = header.chunks.emplace_back ();
      chunk.place  = in.place;
      append_tokens (chunk, at, at + 1, true);
      chunk.head = chunk.tokens.size ();
      return chunk;
    }

    Chunk& add (const Scope& in, size_t from, size_t to)
    {
      Chunk& chunk = header.chunks.emplace_back ();
      chunk.place = in.place;
      chunk.owner = in.owner;
      append_tokens (chunk, from, to);
      chunk.head = chunk.result = chunk.tokens.size ();
      return chunk;
    }

    Chunk& add (const Scope& in, size_t from, size_t body, size_t to)
    {
      Chunk& chunk = add (in, from, body);
      append_tokens (chunk, body, to);
      return chunk;
    }

    void append_tokens (Chunk& chunk, size_t from, size_t to, bool own = false)
    {
      for (size_t i = from; i < to && i < t.size (); ++i)
      {
        if (t [i].kind != Token::Directive) { chunk.tokens.push_back (t [i]); continue; }

        const auto& line = file.directives [t [i].number];
        chunk.tokens.push_back ({ Token::Sign, "#" });
        chunk.tokens.insert (chunk.tokens.end (), line.begin (), line.end ());
        chunk.tokens.push_back ({ Token::Sign, "\n" });

        if (! is_macro (line)) continue;
        if (own) chunk.names.push_back (line [1].text), chunk.macro = true;
        else     inner.push_back (i); // Macros don't care about braces
      }
    }

    void words (Words& out, size_t from, size_t to) const
    {
      for (size_t i = from; i < to && i < t.size (); ++i)
        if (word (i) && ! keyword (t [i].text)) out.push_back (t [i].text);
    }

    void scope (size_t i, size_t end, const Scope& in)
    {
      while (i < end)
      {
        if (t [i].kind == Token::Directive)
        {
          const auto& line  = file.directives [t [i].number];
          Chunk&      chunk = add_directive (in, i);
          chunk.condition   = ! chunk.macro && ! line.empty () && ! (line.size () > 1 && line [0].text == "pragma" && any (line [1].text, { "once", "region", "endregion" }));
          ++i;
          continue;
        }
        if (sign (i, ";")) { ++i; continue; }

        if (in.in_class && word (i) && any (t [i].text, { "public", "protected", "private" }) && sign (i + 1, ":"))
        {
          add (in, i, i + 2).names = in.owner;
          i += 2;
          continue;
        }

        size_t open = i;
        if      (word (i, "namespace") || (word (i, "inline") && word (i + 1, "namespace"))) while (open < end && ! sign (open, "{") && ! sign (open, ";") && ! sign (open, "=")) ++open;
        else if (word (i, "extern") && i + 1 < end && t [i + 1].kind == Token::Text)          open = i + 2;

        if (open != i && sign (open, "{") && match [open])
        {
          Scope inner = in;
          inner.place = place_of (in, i, open);
          scope (open + 1, match [open], inner);
          i = match [open] + 1;
          continue;
        }
        i = declaration (i, end, in);
        for (const size_t at : std::exchange (inner, { })) add_directive (in, at);
      }
    }

    // Returns where the next one starts
    size_t declaration (size_t start, size_t end, const Scope& in)
    {
      const auto broken = [&](const char* why)
      {
        Chunk& chunk  = add (in, start, end);
        if (! in.in_class) chunk.unclear = why;
        else               chunk.names   = in.owner, words (chunk.names, start, end);
        return end;
      };

      // One without anything else
      if (word (start) && ! keyword (t [start].text) && (start + 1 == end || t [start + 1].kind == Token::Directive))
      {
        Chunk& chunk  = add (in, start, start + 1);
        chunk.unclear = "a macro that declares something";
        return start + 1;
      }

      // "DECLARE_INTERFACE_ (name, base)"
      if (word (start) && t [start].text.starts_with ("DECLARE_INTERFACE") && sign (start + 1, "(") && match [start + 1] && sign (match [start + 1] + 1, "{") && match [match [start + 1] + 1])
      {
        const size_t open = match [start + 1] + 1;
        Scope        inner { place_of (in, start, open), true, { t [start + 2].text } };
        add   (in, start, open + 1).names = inner.owner;
        scope (open + 1, match [open], inner);
        return match [open] + 1;
      }

      // A macro in front of it, or one that makes the whole declaration
      if (word (start) && ! keyword (t [start].text) && ! annotation (t [start].text) && t [start].text != "MIDL_INTERFACE" && sign (start + 1, "(") && match [start + 1])
      {
        const size_t next = match [start + 1] + 1;
        const bool   own  = in.in_class && std::ranges::count (in.owner, t [start].text); // A constructor

        if (! own && (next >= end || t [next].kind != Token::Sign || sign (next, ";") || sign (next, "}")) &&
            ! (word (next) && any (t [next].text, { "const", "noexcept", "override", "final", "volatile", "throw", "try", "requires" })))
        {
          if (opens_struct (start) && match [next - 1])
          {
            Scope inner { place_of (in, start, next), true, { t [start + 2].text } };
            add   (in, start, next).names = inner.owner;
            scope (next, match [next - 1], inner);
            return match [next - 1] + (sign (match [next - 1], "}") ? 1 : 0);
          }

          Chunk& chunk = add (in, start, next);
          for (size_t n = start + 2; n < next; ++n)
            if (word (n) && ! keyword (t [n].text) && (sign (n - 1, "(") || sign (n - 1, ",")) && (sign (n + 1, ")") || sign (n + 1, ","))) chunk.names.push_back (t [n].text);
          if (t [start].text == "DEFINE_ENUM_FLAG_OPERATORS") return next; // Only for that type
          if (t [start].text == "_COM_SMARTPTR_TYPEDEF" && word (start + 2))
          {
            chunk.names.push_back (header.made.emplace_back (std::string (t [start + 2].text) + "Ptr"));
            return next;
          }
          if (in.in_class) chunk.names.insert (chunk.names.end (), in.owner.begin (), in.owner.end ());
          else             chunk.call = t [start].text;
          return next;
        }
      }

      size_t i = start;
      bool   general = false, special = false;    // A template, or one for certain types

      while (word (i, "template"))
      {
        general = true;
        if (! sign (i + 1, "<")) { special = true; ++i; break; } // Made for these types here
        const size_t open = ++i;
        for (int depth = 0; i < end; ++i)
        {
          if      (sign (i, "<")) ++depth;
          else if (sign (i, ">") && --depth == 0) break;
          else if ((sign (i, "(") || sign (i, "{")) && match [i]) i = match [i];
        }
        if (i == open + 1) special = true;
        ++i;
      }

      size_t head = i, key = 0, body = 0, type_body = 0, first_equals = 0, first_paren = 0;
      bool   parameters = false, list = false, op = false, ended = false, glued = false;
      Words  found;

      for (; i < end && ! ended; )
      {
        if (t [i].kind == Token::Word)
        {
          if (! parameters && ! first_equals && ! key && any (t [i].text, { "class", "struct", "union", "enum", "interface", "MIDL_INTERFACE" })) key = i;
          else if (word (i, "operator") && ! first_equals)
          {
            op = true;
            ++i;
            if (i < end && t [i].kind == Token::Text && word (i + 1)) found.push_back (t [i + 1].text), op = false, i += 2; // "12_name"
            if (sign (i, "(") && sign (i + 1, ")")) i += 2;
            while (i < end && ! sign (i, "(") && ! sign (i, ";")) ++i;
            continue;
          }
          ++i;
          continue;
        }
        if (t [i].kind != Token::Sign) { ++i; continue; }

        const char c = t [i].text [0];
        if (c == ';') { ended = true; ++i; break; }
        if (c == '}') return broken ("a brace too many");

        if (c == '(' || c == '[')
        {
          if (! match [i]) return broken ("an open bracket");
          const bool attribute = i > start && word (i - 1) && (annotation (t [i - 1].text) || any (t [i - 1].text, { "__declspec", "_declspec", "MIDL_INTERFACE", "alignas", "decltype", "__attribute__", "__pragma", "noexcept", "explicit", "requires", "throw" }));

          if (c == '(' && ! attribute && ! first_equals && ! type_body && ! list)
          {
            // "STDMETHOD_ (type, name) (parameters)"
            if (op) parameters = true;
            else if (! parameters && i > start && word (i - 1) && ! keyword (t [i - 1].text) && sign (match [i] + 1, "("))
            {
              words (found, t [i - 1].text.starts_with ("STDMETHOD") ? match [i] - 1 : i + 1, match [i]);
              glued = true;
            }
            else if (i > start && word (i - 1) && ! keyword (t [i - 1].text))
            {
              found.push_back (t [i - 1].text);
              for (size_t q = i - 1; q >= start + 2 && sign (q - 1, "::") && word (q - 2); q -= 2) found.push_back (t [q - 2].text);
              if (! parameters) first_paren = i;
              parameters = true;
            }
            // "(*name)"
            else if (! sign (i - 1, ")") && std::any_of (t.begin () + i + 1, t.begin () + match [i], [](const Token& x) { return x.kind == Token::Sign && any (x.text, { "*", "&", "^" }); }))
              words (found, i + 1, match [i]);
            else if (sign (i - 1, ")")) parameters = true;
          }
          else if (c == '[' && ! first_equals && ! parameters && i > start && word (i - 1) && ! keyword (t [i - 1].text)) found.push_back (t [i - 1].text);
          i = match [i] + 1;
          continue;
        }

        if (c == '=' && ! first_equals && ! type_body)
        {
          first_equals = i;
          if (i > start && word (i - 1) && ! keyword (t [i - 1].text)) found.push_back (t [i - 1].text);
        }
        if (c == ':' && t [i].text.size () == 1 && parameters && ! first_equals) list = true;
        if (c == ',' && ! type_body && ! list)
        {
          size_t n = i + 1;
          while (sign (n, "*") || sign (n, "&")) ++n;
          if (n + 1 < end && t [n + 1].kind == Token::Sign && any (t [n + 1].text, { "=", ",", ";", "{", "(", "[", ":" })) words (found, n, n + 1);
        }

        if (c == '{')
        {
          if (! match [i]) return broken ("an open brace");

          if      (first_equals || type_body) i = match [i] + 1;
          else if (key && ! parameters)      type_body = i, i = match [i] + 1;
          else if (list && ! sign (i - 1, ")") && ! sign (i - 1, "}")) i = match [i] + 1; // "a {1}" in front of the body
          else if (parameters || op)
          {
            body  = i;
            i     = match [i] + 1;
            ended = true;
          }
          else
          {
            if (i > start && word (i - 1) && ! keyword (t [i - 1].text)) found.push_back (t [i - 1].text);
            first_equals = i;
            i            = match [i] + 1;
          }
          continue;
        }
        ++i;
      }
      if (! ended) return broken ("no end");

      const auto has = [&](const char* text, size_t to) { for (size_t n = start; n < to; ++n) if (word (n, text)) return true; return false; };

      // --- Classes ---

      if (type_body)
      {
        const bool is_enum = word (key, "enum");
        const size_t close = match [type_body];

        // The last name in front of the body, its bases, or what it is made for
        Words name;                          // Macros can be beside it
        for (size_t n = key + 1; n < type_body; ++n)
        {
          if (sign (n, "(") && match [n]) { n = match [n]; continue; }
          if (sign (n, "<")) special = true, words (name, n, type_body); // Library code uses it through the types that it is for
          if (sign (n, ":") || sign (n, "<") || word (n, "final")) break;
          if (word (n) && ! keyword (t [n].text) && ! annotation (t [n].text) && ! sign (n + 1, "::")) name.push_back (t [n].text);
        }

        Words variables;                     // "override" can be one too
        for (size_t n = close + 1; n < i; ++n)
          if (word (n) && (! keyword (t [n].text) || any (t [n].text, { "override", "final" }))) variables.push_back (t [n].text);

        if (is_enum)
        {
          Chunk& chunk = add (in, start, i);
          chunk.names = name;
          if (! word (key + 1, "class") && ! word (key + 1, "struct")) words (chunk.names, type_body + 1, close);
          chunk.aside = variables.empty ();
          chunk.names.insert (chunk.names.end (), variables.begin (), variables.end ());
          if (in.in_class && ! variables.empty ()) chunk.names.insert (chunk.names.end (), in.owner.begin (), in.owner.end ());
          return i;
        }

        Scope inner { place_of (in, start, type_body), true, { } };
        inner.special = special;
        if (! name.empty ()) inner.owner = name;
        else if (in.in_class) inner.owner = in.owner, inner.owner.insert (inner.owner.end (), variables.begin (), variables.end ());
        else                  inner.owner = variables;
        if (name.empty () && inner.owner.empty ()) words (inner.owner, type_body + 1, close); // Its members can be used like variables

        Chunk& chunk = add (in, start, type_body + 1);
        chunk.names  = inner.owner;

        if (! variables.empty ())
        {
          Chunk& after = add (in, close, i);
          after.names  = in.in_class ? in.owner : variables;
          after.head = after.tokens.size ();
          for (const auto& owner : inner.owner) after.tokens.push_back ({ Token::Word, owner });
          after.result = after.tokens.size ();
          after.code = ! in.in_class && ! has ("typedef", key) && ! has ("extern", key) && std::none_of (t.begin () + close, t.begin () + i, [](const Token& x) { return x.text == "extern"; });
        }
        scope (type_body + 1, close, inner);
        return i;
      }

      // --- All others ---

      const size_t last   = body ? body : i - 1;
      Chunk&       chunk  = add (in, start, first_equals ? first_equals : last, i);
      const bool   type   = word (head, "typedef") || word (head, "using");
      if (type) chunk.result = chunk.tokens.size ();
      if (first_paren && ! op && ! type && ! first_equals && ! has ("auto", last)) chunk.result = min (chunk.head, first_paren - start);

      if (word (head, "static_assert")) return i;
      if (word (head, "using") && word (head + 1, "namespace")) { chunk.unclear = "using namespace"; return i; }

      if (word (head, "typedef")) words (found, max (head + 1, last - 1), last);
      else if (word (head, "using") && ! first_equals) words (found, last - 1, last);
      else if (key && ! parameters && ! first_equals) words (found, key + 1, last); // "struct X;"
      else if (! parameters && ! first_equals && ! body && last > start && word (last - 1) && ! keyword (t [last - 1].text)) found.push_back (t [last - 1].text);

      if (in.in_class)
      {
        // Anything else is used through the class. A virtual one too, since its address is in every object
        const bool own    = std::ranges::any_of (found, [&](std::string_view n) { return std::ranges::count (in.owner, n) != 0; });
        const bool method = parameters && ! op && ! own && ! found.empty ();
        if (method) chunk.methods = found;

        // Library code calls some by itself
        static const std::unordered_set <std::string_view> known = { "lock", "unlock", "try_lock", "lock_shared", "unlock_shared", "try_lock_shared", "try_lock_for", "try_lock_until", "begin", "end", "cbegin", "cend",
          "rbegin", "rend", "size", "data", "empty", "swap", "allocate", "deallocate", "construct", "destroy", "max_size", "what", "length", "compare", "copy", "move", "assign", "find", "eq", "lt", "push_back",
          "pop_back", "back", "front", "insert", "erase", "emplace", "emplace_back", "get", "release", "reset", "count", "now", "hash", "value", "await_ready", "await_suspend", "await_resume", "write", "read", "put" };
        const bool library = in.special || std::ranges::any_of (found, [](std::string_view n) { return known.contains (n); });
        if (type || (has ("friend", last) && parameters)) chunk.names = found;
        chunk.aside = has ("friend", last) && ! parameters;
        if (! type && (! method || glued || library || has ("virtual", last) || has ("friend", last) || has ("override", i) || has ("final", i))) chunk.names.insert (chunk.names.end (), in.owner.begin (), in.owner.end ());
        return i;
      }

      const bool found_by_type = std::ranges::any_of (found, [&](std::string_view n) { return any (n, { "to_json", "from_json", "swap", "begin", "end", "hash_value", "size", "data", "get" }); });
      if (op || special || found_by_type) words (chunk.implicit, start, last);
      if (! op && ! special)              chunk.names.insert (chunk.names.end (), found.begin (), found.end ());

      if (chunk.names.empty () && chunk.implicit.empty ()) chunk.unclear = "a declaration without a name";

      const auto inlined = [&]
      {
        return general || std::any_of (t.begin () + start, t.begin () + last, [](const Token& x)
        {
          return any (x.text, { "inline", "__inline", "__forceinline", "constexpr", "consteval" }) || x.text.find ("INLINE") != std::string_view::npos;
        });
      };
      if (body) chunk.code = ! inlined () && ! has ("static", last);
      else if (! type && ! key && ! has ("extern", last) && ! has ("EXTERN_C", last) && ! has ("constexpr", last))
      {
        // A function without its code, or a variable that is made with these values. Without one of these words, only one file could have it
        const bool variable = has ("static", last) || has ("inline", last) || has ("const", first_paren),
                   function = parameters && ! first_equals && first_paren && (is_function (first_paren) || ! variable);
        const bool lambda   = first_equals && sign (first_equals + 1, "[") && sign (first_equals + 2, "]");
        chunk.code = ! function && ! lambda && ! is_plain (start, last, first_equals);
      }
      return i;
    }

    // "f (int x)", not "x (1)"
    bool is_function (size_t open) const
    {
      const size_t close = match [open];
      if (close == open + 1) return true;
      if (t [open + 1].kind == Token::Text || sign (open + 1, "&") || sign (open + 1, "-")) return false;
      if (word (open + 1) && keyword (t [open + 1].text) && ! any (t [open + 1].text, { "true", "false", "nullptr", "new", "this", "sizeof" })) return true;
      for (size_t i = open + 1; i < close; ++i)
        if ((word (i) && word (i + 1)) || ((sign (i, "*") || sign (i, "&")) && (word (i + 1) || sign (i + 1, ",") || sign (i + 1, ")")))) return true;
      return false;
    }

    // Of a type that the compiler can fill in by itself
    bool is_plain (size_t from, size_t to, size_t value) const
    {
      static const std::unordered_set <std::string_view> types = { "GUID", "IID", "CLSID", "DWORD", "WORD", "BYTE", "UINT", "INT", "LONG", "ULONG", "BOOL", "FLOAT", "HRESULT", "size_t", "UINT32", "UINT64",
        "INT64", "DWORD64", "ULONG64", "LONG64", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t", "uintptr_t", "intptr_t", "DEVPROPKEY", "PROPERTYKEY" };

      const size_t end = value ? value : to;
      for (size_t i = from; i + 1 < end; ++i)
        if (word (i) && ! keyword (t [i].text) && ! types.contains (t [i].text)) return false;
      for (size_t i = from; i < end; ++i)
        if (word (i, "auto") || word (i, "thread_local")) return false;
      for (size_t i = end; i < to; ++i)
        if (sign (i, "(")) return false;
      return true;
    }
  };

  // --- What changed ---

  static std::string shown (const Header& header) { return utf8 (fs::path (header.name).filename ()); }

  void compare (const Header& before, const Header& after)
  {
    const auto& a = before.chunks;
    const auto& b = after .chunks;

    size_t head = 0, tail = 0;
    while (head < min (a.size (), b.size ())        && a [head] == b [head])                                         ++head;
    while (tail < min (a.size (), b.size ()) - head && a [a.size () - 1 - tail] == b [b.size () - 1 - tail]) ++tail;

    const size_t n = a.size () - head - tail, m = b.size () - head - tail;
    if (n * m > 4'000'000) return need_all ("too much of " + shown (after) + " changed");

    // The most that both have in the same order. The rest was taken away or added
    std::vector <uint32_t> longest ((n + 1) * (m + 1));
    const auto             at = [&](size_t x, size_t y) -> uint32_t& { return longest [x * (m + 1) + y]; };

    for (size_t x = n; x-- > 0; )
      for (size_t y = m; y-- > 0; )
        at (x, y) = a [head + x] == b [head + y] ? at (x + 1, y + 1) + 1 : max (at (x + 1, y), at (x, y + 1));

    for (size_t x = 0, y = 0; x < n || y < m; )
    {
      if      (x < n && y < m && a [head + x] == b [head + y]) ++x, ++y;
      else if (y == m || (x < n && at (x + 1, y) >= at (x, y + 1))) changed (before, a [head + x++]);
      else                                                         changed (after,  b [head + y++]);
    }
  }

  static bool own_name (std::string_view name)
  {
    while (name.starts_with ('_')) name.remove_prefix (1);
    return name.size () > 2 && (name.starts_with ("SK") || name.starts_with ("sk")) && (name [2] == '_' || isupper ((unsigned char)name [2])); // Not "skip"
  }

  void changed (const Header& header, const Chunk& chunk)
  {
    same = false;
    if (chunk.condition) return need_all ("#" + std::string (chunk.tokens.size () > 1 ? chunk.tokens [1].text : "") + " in " + shown (header) + " changed");

    // Windows' headers can use it too
    if (chunk.macro && ! std::ranges::all_of (chunk.names, own_name)) return need_all ("the macro " + std::string (chunk.names [0]) + " in " + shown (header) + " changed");
    if (chunk.macro) macros.insert (chunk.names.begin (), chunk.names.end ());
    pending.push_back ({ &header, &chunk });
  }

  struct Use { const Header* header; const Chunk* chunk; };
  std::vector <Use> pending;

  // --- What that leads to ---

  // "a##b" makes names that are written nowhere. This is what they can be made of
  using Pieces = std::unordered_set <std::string_view>;
  std::unordered_map <std::string_view, Pieces> gluing; // The macros that do, or that use one that does, and the words in them

  // Whether a name can be put together from two or more pieces
  static bool glued (std::string_view name, const Pieces& pieces)
  {
    std::array <char, 256> reached = { 1 };
    if (name.size () >= reached.size ()) return true;

    for (size_t from = 0; from < name.size (); ++from)
    {
      if (! reached [from]) continue;
      for (size_t to = from + 1; to <= name.size (); ++to)
        if (! reached [to] && (from || to < name.size ()) && pieces.contains (name.substr (from, to - from))) reached [to] = 1;
    }
    return reached [name.size ()] != 0;
  }

  bool any_glued (const Pieces& pieces) const
  {
    const auto can_be = [&](std::string_view name) { return glued (name, pieces); };
    return std::ranges::any_of (names, can_be) || std::ranges::any_of (methods | std::views::keys, can_be);
  }

  // All names that can lead to something of a class: itself, what is declared with it, and so on
  std::map <std::string_view, std::unordered_set <std::string_view>>       leading_to;
  std::unordered_map <std::string_view, std::vector <const Chunk*>>        types;    // The declarations that mention a name, apart from the code in them

  const std::unordered_set <std::string_view>& ways_to (std::string_view owner)
  {
    auto& ways = leading_to [owner];
    if (! ways.empty ()) return ways;

    std::vector <std::string_view> open = { owner };
    ways.insert (owner);
    while (! open.empty ())
    {
      const auto name = open.back ();
      open.pop_back ();
      for (const Chunk* chunk : types [name])
      {
        for (const auto more : chunk->names)   if (ways.insert (more).second) open.push_back (more);
        for (const auto more : chunk->methods) if (ways.insert (more).second) open.push_back (more);
      }
    }
    return ways;
  }

  // Not those of a single letter, which any name could be made of, unless it is right beside the ##
  static void add_pieces (const std::vector <Token>& tokens, Pieces& out)
  {
    // "# define name(a, b)"
    std::unordered_set <std::string_view> parameters;
    if (tokens.size () > 3 && tokens [1].text == "define" && tokens [3].text == "(" && tokens [3].text.data () == tokens [2].text.data () + tokens [2].text.size ())
      for (size_t i = 4; i < tokens.size () && tokens [i].text != ")"; ++i) parameters.insert (tokens [i].text);

    for (size_t i = 0; i < tokens.size (); ++i)
    {
      const Token& token = tokens [i];
      if ((token.kind != Token::Word && token.kind != Token::Text) || parameters.contains (token.text)) continue;
      if (token.text.size () > 1 || token.kind == Token::Text || (i && tokens [i - 1].text == "##") || (i + 1 < tokens.size () && tokens [i + 1].text == "##")) out.insert (token.text);
    }
  }

  // What a text can make names of: its words, and those in the macros that it uses. False if none of these puts names together
  bool find_pieces (const std::vector <Token>& tokens, Pieces& out) const
  {
    bool glues = false;
    for (const Token& token : tokens)
    {
      if (token.text == "##") { glues = true; continue; }
      const auto it = token.kind == Token::Word ? gluing.find (token.text) : gluing.end ();
      if (it != gluing.end ()) out.insert (it->second.begin (), it->second.end ()), glues = true;
    }
    if (glues) add_pieces (tokens, out);
    return glues;
  }

  void find_gluing ()
  {
    for (bool again = true; again; )
    {
      again = false;
      for (const auto& one : headers)
      {
        const Header& header = *one;
        for (const Chunk& chunk : header.chunks)
        {
          Pieces found;
          if (! chunk.macro || ! find_pieces (chunk.tokens, found)) continue;

          Pieces& known = gluing [chunk.names [0]];
          const size_t before = known.size ();
          known.insert (found.begin (), found.end ());
          known.insert ("");
          again |= known.size () != before;
        }
      }
    }
  }

  void spread ()
  {
    if (! all.empty ()) return;

    // Libraries that know nothing of Special K can't use anything of it, although they have some of the same words
    if (std::ranges::none_of (pending, [](const Use& use) { return use.header->library; }))
      std::erase_if (headers, [](const auto& header) { return header->library; });

    std::unordered_map <std::string_view, std::vector <Use>> mentions;
    std::vector <std::pair <Use, Pieces>>                    uses_gluing;
    std::unordered_set <std::string_view>                    declared, macro_names;
    std::unordered_set <const Chunk*>                        done;

    find_gluing ();

    for (const auto& one : headers)
    {
      const Header& header = *one;
      for (const Chunk& chunk : header.chunks)
      {
        if (Pieces pieces; find_pieces (chunk.tokens, pieces)) uses_gluing.push_back ({ { &header, &chunk }, std::move (pieces) });

        // Only C needs it: "#define INTERFACE name"
        if (chunk.macro && chunk.names [0] == "INTERFACE") continue;

        chunk.each_use ([&](std::string_view name) { if (auto& list = mentions [name]; list.empty () || list.back ().chunk != &chunk) list.push_back ({ &header, &chunk }); });

        // Its type can come from anything in it
        const bool open = chunk.macro || chunk.unclear || std::any_of (chunk.tokens.begin (), chunk.tokens.begin () + chunk.head, [](const Token& token) { return token.text == "auto"; });
        if (! chunk.aside)
          for (size_t i = 0; i < (open ? chunk.tokens.size () : chunk.result); ++i)
            if (chunk.tokens [i].kind == Token::Word && std::ranges::find (chunk.names, chunk.tokens [i].text) == chunk.names.end ()) types [chunk.tokens [i].text].push_back (&chunk);
        for (const auto name : chunk.names) (chunk.macro ? macro_names : declared).insert (name);
      }
    }

    // What a condition says depends on nothing but macros
    for (bool again = ! macros.empty (); again; )
    {
      again = false;
      for (const auto& one : headers)
      {
        const Header& header = *one;
        for (const Chunk& chunk : header.chunks)
        {
          if ((! chunk.macro && ! chunk.condition) || ! has_word (chunk.tokens, [&](std::string_view name) { return macros.contains (name); })) continue;
          if (chunk.condition && chunk.tokens.size () > 1 && chunk.tokens [1].text != "include") return need_all ("a condition depends on it, in " + shown (header));
          if (chunk.macro) for (const auto name : chunk.names) again |= macros.insert (name).second;
        }
      }
    }

    // Names that were not looked for yet in what glues names together
    Words  fresh;
    Pieces all_pieces;
    for (const auto& [_, pieces] : uses_gluing) all_pieces.insert (pieces.begin (), pieces.end ());

    while (! pending.empty () || ! fresh.empty ())
    {
      if (pending.empty ())
      {
        std::erase_if (fresh, [&](std::string_view name) { return ! glued (name, all_pieces); });
        if (! fresh.empty ())
          for (const auto& [use, pieces] : uses_gluing)
            if (! done.contains (use.chunk) && std::ranges::any_of (fresh, [&](std::string_view name) { return glued (name, pieces); })) pending.push_back (use);
        fresh.clear ();
        continue;
      }

      const auto [header, chunk] = pending.back ();
      pending.pop_back ();
      if (! done.insert (chunk).second || chunk->condition) continue;

      const auto where = [&]
      {
        std::string text;
        for (size_t i = 0; i < min (chunk->tokens.size (), (size_t)8); ++i) text += (i ? " " : "") + std::string (chunk->tokens [i].text);
        return shown (*header) + ": " + text;
      };

      // It can only declare what is written there, unless it glues names together
      if (! chunk->call.empty () && (gluing.contains (chunk->call) || (! macro_names.contains (chunk->call) && ! chunk->call.starts_with ("DEFINE_"))))
        return need_all ("a macro that declares something, in " + where ());

      if (chunk->unclear)   return need_all (std::string (chunk->unclear) + ", in " + where ());
      if (chunk->code)      initialized.insert (header->name);

      // Not the macros beside its name
      Words added = chunk->names;
      if (! chunk->macro && std::ranges::any_of (added, [&](std::string_view name) { return ! macro_names.contains (name); }))
        std::erase_if (added, [&](std::string_view name) { return macro_names.contains (name); });
      if (! chunk->implicit.empty ())
      {
        // Of the types that it is for, those that other headers know
        size_t own = 0;
        for (const auto name : chunk->implicit) if (declared.contains (name) && ! macro_names.contains (name)) added.push_back (name), ++own;
        if (! own) return need_all ("an operator for types of others, in " + where ());
      }

      for (const auto name : chunk->methods)
      {
        for (const auto owner : chunk->owner)
        {
          if (! methods [name].insert (owner).second) continue;
          fresh.push_back (name);

          const auto& ways = ways_to (owner);
          const auto  leads = [&](std::string_view word) { return ways.contains (word); };
          for (const Use& use : mentions [name])
            if (! done.contains (use.chunk) && (std::ranges::any_of (use.chunk->owner, leads) || has_word (use.chunk->tokens, leads))) pending.push_back (use);
        }
      }
      for (const auto name : added)
      {
        if (name == "std" || ! names.insert (name).second) continue;
        fresh.push_back (name);
        for (const Use& use : mentions [name]) if (! done.contains (use.chunk)) pending.push_back (use);
      }
    }
  }
};
