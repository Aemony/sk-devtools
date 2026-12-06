// x86 and x64 machine code: where the parts of an instruction are, moving instructions elsewhere, and a small
// assembler. Part of server.cpp; mcp/test/asm-test.cpp tests it.
//
// The decoder only finds the parts of an instruction (prefixes, opcode, ModRM, displacement, immediate) and its
// length. What an instruction does is still said by the debugger engine (Disassembler in memory.inl), which also
// checks the lengths. The assembler knows the common integer and SSE instructions, in the Intel syntax that the
// debugger engine writes, so that its output can be assembled again.

namespace x86
{
using u64 = unsigned long long;
using std::string;

// ---- Decoding ----------------------------------------------------------------------

struct Insn
{
  int  length = 0;
  int  map = 0;                 // 0: one byte, 1: 0F, 2: 0F 38, 3: 0F 3A; EVEX also 5 and 6
  BYTE op = 0;
  bool modrm = false;
  BYTE mod = 0, reg = 0, rm = 0;
  int  disp_at = 0, disp_size = 0;
  int  imm_at = 0, imm_size = 0;
  bool rip = false;             // The displacement is relative to the end of the instruction
  enum Branch { NONE, JMP, JCC, CALL, LOOP } branch = NONE;
  int  rel_size = 0;            // A relative branch: its offset is the immediate
  BYTE cc = 0;                  // Of a conditional jump
  bool operand_size = false, address_size = false, w = false, vex = false;

  bool memory (void) const { return modrm && mod != 3; }
};

static int  s32 (const BYTE* p) { int v; memcpy (&v, p, 4); return v; }
static void put32 (BYTE* p, long long v) { const int x = (int)v; memcpy (p, &x, 4); }

// False if it is not a valid instruction, or one this does not know
static bool decode (const BYTE* p, size_t n, bool x64, Insn* d, string* why)
{
  *d = Insn ();
  size_t i = 0;
  bool   f2 = false, f3 = false;

  for (; i < n && i < 14; ++i)
  {
    const BYTE b = p [i];
    if      (b == 0x66) d->operand_size = true;
    else if (b == 0x67) d->address_size = true;
    else if (b == 0xF2) f2 = true;
    else if (b == 0xF3) f3 = true;
    else if (b != 0xF0 && b != 0x2E && b != 0x36 && b != 0x3E && b != 0x26 && b != 0x64 && b != 0x65) break;
  }
  if (x64 && i < n && (p [i] & 0xF0) == 0x40) { d->w = (p [i] & 8) != 0; ++i; }
  if (i + 1 > n) { *why = "cut off"; return false; }

  const BYTE b    = p [i];
  int        imm  = 0;
  const int  z    = d->operand_size ? 2 : 4;
  bool       modrm = false;
  int        moffs = 0;

  auto escape = [&](BYTE next) { return x64 || (next & 0xC0) == 0xC0; }; // In 32-bit code C4, C5 and 62 can be LES, LDS and BOUND

  if ((b == 0xC4 || b == 0xC5) && i + 2 < n && escape (p [i + 1]))
  {
    d->vex = true;
    if (b == 0xC5) { d->map = 1; i += 2; }
    else           { d->map = p [i + 1] & 0x1F; d->w = (p [i + 2] & 0x80) != 0; i += 3; }
    if (i >= n || d->map < 1 || d->map > 3) { *why = "unknown VEX map"; return false; }
    d->op = p [i++];
    modrm = ! (d->map == 1 && d->op == 0x77);
    if (d->map == 3 || (d->map == 1 && ((d->op >= 0x70 && d->op <= 0x73) || d->op == 0xC2 || (d->op >= 0xC4 && d->op <= 0xC6)))) imm = 1;
  }
  else if (b == 0x62 && i + 4 < n && escape (p [i + 1]))
  {
    d->vex = true;
    d->map = p [i + 1] & 7;
    d->w   = (p [i + 2] & 0x80) != 0;
    i += 4;
    if (d->map == 0 || d->map == 4 || d->map == 7) { *why = "unknown EVEX map"; return false; }
    d->op = p [i++];
    modrm = true;
    if (d->map == 3 || (d->map == 1 && ((d->op >= 0x70 && d->op <= 0x73) || d->op == 0xC2 || (d->op >= 0xC4 && d->op <= 0xC6)))) imm = 1;
  }
  else if (b == 0x8F && i + 1 < n && (p [i + 1] & 0x1F) >= 8) { *why = "XOP instructions are not known"; return false; }
  else if (b == 0x0F)
  {
    if (i + 2 > n) { *why = "cut off"; return false; }
    const BYTE b2 = p [i + 1];
    if (b2 == 0x38 || b2 == 0x3A)
    {
      if (i + 3 > n) { *why = "cut off"; return false; }
      d->map = b2 == 0x38 ? 2 : 3;
      d->op  = p [i + 2];
      i += 3;
      modrm = true;
      if (d->map == 3) imm = 1;
    }
    else if (b2 == 0x0F) { *why = "3DNow! instructions are not known"; return false; }
    else
    {
      d->map = 1;
      d->op  = b2;
      i += 2;
      const BYTE o = d->op;
      modrm = ! ((o >= 0x05 && o <= 0x09) || o == 0x0B || o == 0x0E || (o >= 0x30 && o <= 0x37) || o == 0x77 ||
                 (o >= 0x80 && o <= 0x8F) || (o >= 0xA0 && o <= 0xA2) || (o >= 0xA8 && o <= 0xAA) || (o >= 0xC8 && o <= 0xCF));
      if ((o >= 0x70 && o <= 0x73) || o == 0xA4 || o == 0xAC || o == 0xBA || o == 0xC2 || (o >= 0xC4 && o <= 0xC6)) imm = 1;
      if ((o == 0x78 || o == 0x79) && (d->operand_size || f2)) { *why = "SSE4a instructions are not known"; return false; }
      if (o >= 0x80 && o <= 0x8F)
      {
        if (d->operand_size) { *why = "16-bit branches are not supported"; return false; }
        imm = 4; d->rel_size = 4; d->branch = Insn::JCC; d->cc = o & 15;
      }
    }
  }
  else
  {
    const BYTE o = b;
    d->op = o;
    ++i;

    static const BYTE invalid64 [] = { 0x06, 0x07, 0x0E, 0x16, 0x17, 0x1E, 0x1F, 0x27, 0x2F, 0x37, 0x3F, 0x60, 0x61, 0x62,
                                       0x82, 0x9A, 0xC4, 0xC5, 0xCE, 0xD4, 0xD5, 0xD6, 0xEA };
    if (x64) for (BYTE v : invalid64) if (o == v) { *why = "not valid in 64-bit code"; return false; }

    if (o < 0x40)
    {
      modrm = (o & 7) < 4;
      if ((o & 7) == 4) imm = 1;
      if ((o & 7) == 5) imm = z;
    }
    else modrm = o == 0x62 || o == 0x63 || o == 0x69 || o == 0x6B || (o >= 0x80 && o <= 0x8F) || o == 0xC0 || o == 0xC1 ||
                 o == 0xC4 || o == 0xC5 || o == 0xC6 || o == 0xC7 || (o >= 0xD0 && o <= 0xD3) || (o >= 0xD8 && o <= 0xDF) ||
                 o == 0xF6 || o == 0xF7 || o == 0xFE || o == 0xFF;

    if (o == 0x68 || o == 0x69 || o == 0x81 || o == 0xA9 || o == 0xC7) imm = z;
    if (o == 0x6A || o == 0x6B || o == 0x80 || o == 0x82 || o == 0x83 || o == 0xA8 || (o >= 0xB0 && o <= 0xB7) ||
        o == 0xC0 || o == 0xC1 || o == 0xC6 || o == 0xCD || o == 0xD4 || o == 0xD5 || (o >= 0xE4 && o <= 0xE7)) imm = 1;
    if (o >= 0xB8 && o <= 0xBF) imm = d->w ? 8 : z;
    if (o == 0xC2 || o == 0xCA) imm = 2;
    if (o == 0xC8) imm = 3;
    if (o == 0x9A || o == 0xEA) imm = d->operand_size ? 4 : 6;
    if (o >= 0xA0 && o <= 0xA3) moffs = x64 ? (d->address_size ? 4 : 8) : (d->address_size ? 2 : 4);

    if (o >= 0x70 && o <= 0x7F) { imm = 1; d->rel_size = 1; d->branch = Insn::JCC; d->cc = o & 15; }
    if (o >= 0xE0 && o <= 0xE3) { imm = 1; d->rel_size = 1; d->branch = Insn::LOOP; }
    if (o == 0xEB)              { imm = 1; d->rel_size = 1; d->branch = Insn::JMP; }
    if (o == 0xE8 || o == 0xE9)
    {
      if (d->operand_size) { *why = "16-bit branches are not supported"; return false; }
      imm = 4; d->rel_size = 4; d->branch = o == 0xE8 ? Insn::CALL : Insn::JMP;
    }
  }

  if (modrm)
  {
    if (i >= n) { *why = "cut off"; return false; }
    const BYTE m = p [i++];
    d->modrm = true;
    d->mod = m >> 6; d->reg = (m >> 3) & 7; d->rm = m & 7;
    int disp = 0;
    if (d->mod != 3)
    {
      if (! x64 && d->address_size) { *why = "16-bit addressing is not supported"; return false; }
      if (d->rm == 4)
      {
        if (i >= n) { *why = "cut off"; return false; }
        const BYTE sib = p [i++];
        if (d->mod == 0 && (sib & 7) == 5) disp = 4;
      }
      else if (d->mod == 0 && d->rm == 5) { disp = 4; d->rip = x64; }
      if (d->mod == 1) disp = 1;
      if (d->mod == 2) disp = 4;
    }
    d->disp_at = (int)i; d->disp_size = disp;
    i += disp;
    if (d->map == 0 && (d->op == 0xF6 || d->op == 0xF7) && d->reg < 2) imm = d->op == 0xF6 ? 1 : z;
  }
  else d->disp_at = (int)i;

  if (moffs) { d->disp_at = (int)i; d->disp_size = moffs; i += moffs; }

  d->imm_at = (int)i; d->imm_size = imm;
  i += imm;
  if (i > 15) { *why = "longer than 15 bytes"; return false; }
  if (i > n)  { *why = "cut off"; return false; }
  d->length = (int)i;
  return true;
}

// The address a relative branch leads to
static u64 branch_target (const BYTE* p, const Insn& d, u64 at, bool x64)
{
  const long long rel = d.rel_size == 1 ? (signed char)p [d.imm_at] : s32 (p + d.imm_at);
  const u64       t   = at + d.length + rel;
  return x64 ? t : t & 0xFFFFFFFF;
}

// The address that a RIP-relative operand refers to
static u64 rip_target (const BYTE* p, const Insn& d, u64 at) { return at + d.length + s32 (p + d.disp_at); }

static bool fits32 (long long v) { return v >= INT_MIN && v <= INT_MAX; }

// The bytes of an instruction at from, moved to to: relative branches and RIP-relative operands still lead to the same
// place. Short jumps become near ones, so it can be longer.
static bool relocate (const BYTE* p, const Insn& d, bool x64, u64 from, u64 to, std::vector <BYTE>* out, string* why)
{
  out->assign (p, p + d.length);

  if (d.branch == Insn::LOOP) { *why = "loop and jrcxz cannot be moved"; return false; }

  if (d.rel_size)
  {
    const u64 target = branch_target (p, d, from, x64);
    if (d.rel_size == 1)
      *out = d.branch == Insn::JMP ? std::vector <BYTE> { 0xE9, 0, 0, 0, 0 } : std::vector <BYTE> { 0x0F, (BYTE)(0x80 | d.cc), 0, 0, 0, 0 };
    const long long rel = (long long)(target - (to + out->size ()));
    if (x64 && ! fits32 (rel)) { *why = "the branch target is more than 2 GB from the new place"; return false; }
    put32 (out->data () + out->size () - 4, rel);
  }

  if (d.rip)
  {
    if (d.address_size) { *why = "32-bit RIP-relative addresses are not supported"; return false; }
    const long long disp = (long long)(rip_target (p, d, from) - (to + d.length));
    if (! fits32 (disp)) { *why = "what it refers to is more than 2 GB from the new place"; return false; }
    put32 (out->data () + d.disp_at, disp);
  }
  return true;
}

// ---- Assembling --------------------------------------------------------------------

struct Reg { int num = -1, size = 0; bool xmm = false, high8 = false, rex8 = false; };

static bool reg_of (const string& s, bool x64, Reg* r)
{
  static const char* q [] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi" };
  static const char* d [] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
  static const char* w [] = { "ax",  "cx",  "dx",  "bx",  "sp",  "bp",  "si",  "di"  };
  static const char* b [] = { "al",  "cl",  "dl",  "bl",  "spl", "bpl", "sil", "dil" };
  static const char* h [] = { "ah",  "ch",  "dh",  "bh" };

  *r = Reg ();
  for (int i = 0; i < 8; ++i)
  {
    if (s == q [i]) { r->num = i; r->size = 8; }
    if (s == d [i]) { r->num = i; r->size = 4; }
    if (s == w [i]) { r->num = i; r->size = 2; }
    if (s == b [i]) { r->num = i; r->size = 1; r->rex8 = i >= 4; }
  }
  for (int i = 0; i < 4; ++i) if (s == h [i]) { r->num = i + 4; r->size = 1; r->high8 = true; }

  if (r->num < 0 && s.size () >= 2 && s [0] == 'r' && isdigit ((unsigned char)s [1]))
  {
    char* end = nullptr;
    const long n = strtol (s.c_str () + 1, &end, 10);
    const string rest = end;
    if (n >= 8 && n <= 15)
    {
      r->num = n;
      if      (rest == "")  r->size = 8;
      else if (rest == "d") r->size = 4;
      else if (rest == "w") r->size = 2;
      else if (rest == "b" || rest == "l") r->size = 1;
      else r->num = -1;
    }
  }
  if (r->num < 0 && s.compare (0, 3, "xmm") == 0 && s.size () > 3 && s.find_first_not_of ("0123456789", 3) == string::npos)
  {
    const int n = atoi (s.c_str () + 3);
    if (n <= 15) { r->num = n; r->size = 16; r->xmm = true; }
  }
  if (r->num < 0) return false;
  if (! x64 && (r->num >= 8 || r->size == 8 || r->rex8)) return false;
  return true;
}

struct Operand
{
  enum Kind { NONE, REG, MEM, IMM } kind = NONE;
  Reg       reg;
  int       size = 0;                   // MEM: from "dword ptr" and so on; 0 if not said
  int       base = -1, index = -1, scale = 1, address_size = 0;
  bool      rip = false;                // [rip+...]: disp is relative to the end
  bool      absolute = false;           // MEM: no registers, disp is an address
  BYTE      segment = 0;
  long long value = 0;                  // MEM: displacement; IMM: value
  bool      known = true;               // Has no label that is not placed yet
  bool      is_short = false;
};

// What the assembler can be asked from outside
struct Options
{
  bool x64 = true;
  std::function <bool (const string& name, u64* value)>                                       name; // Modules
  std::function <bool (u64 at, std::vector <BYTE>* bytes, string* why)>                       orig; // {orig}
};

struct Listed { u64 at = 0; std::vector <BYTE> bytes; string source; };

struct Failed { string text; };

class Assembler
{
public:
  Assembler (const Options& o) : m_o (o) { }

  // Each line, or part of a line between ;, is a label (name:), an instruction, db/dw/dd/dq, or {orig}. Numbers are
  // hexadecimal, with or without 0x or h; 0n10 is decimal. # and // start comments.
  bool run (const string& text, u64 at, std::vector <BYTE>* out, std::vector <Listed>* list, string* why)
  {
    try
    {
      split (text);
      for (auto& l : m_lines)
        if (! l.label.empty ())
        {
          if (m_labels.count (l.label)) throw Failed { "The label " + l.label + " is there twice" };
          m_labels [l.label] = at;
        }

      // Until the labels stay where they are; then once more, in earnest
      bool same = false;
      for (int pass = 0; pass < 8 && ! same; ++pass)
      {
        std::map <string, u64> before = m_labels;
        layout (at, false, nullptr, nullptr);
        same = before == m_labels && pass > 0;
      }
      if (! same) throw Failed { "The labels do not settle; use jmp short or near explicitly" };
      layout (at, true, out, list);
      return true;
    }
    catch (const Failed& f) { *why = f.text; return false; }
  }

private:
  struct Line { string label, text, source; };

  const Options&         m_o;
  std::vector <Line>     m_lines;
  std::map <string, u64> m_labels;
  u64                    m_at = 0;       // Of the instruction being assembled
  bool                   m_final = false;
  string                 m_source;

  [[noreturn]] void fail (const string& s) const { throw Failed { s + (m_source.empty () ? "" : ", in: " + m_source) }; }

  static string trim (const string& s)
  {
    const size_t a = s.find_first_not_of (" \t\r\n");
    if (a == string::npos) return "";
    return s.substr (a, s.find_last_not_of (" \t\r\n") - a + 1);
  }

  static string lower (string s) { for (auto& c : s) c = (char)tolower ((unsigned char)c); return s; }

  void split (const string& text)
  {
    string line;
    for (size_t i = 0; i <= text.size (); ++i)
    {
      const char c = i < text.size () ? text [i] : '\n';
      if (c != '\n' && c != ';') { line += c; continue; }

      size_t comment = line.find ('#');
      const size_t slashes = line.find ("//");
      if (slashes < comment) comment = slashes;
      if (comment != string::npos) line.erase (comment);

      string s = trim (line);
      line.clear ();
      // Labels, which may share a line with an instruction
      for (;;)
      {
        const size_t colon = s.find (':');
        if (colon == string::npos || colon == 0) break;
        const string name = lower (s.substr (0, colon));
        if (name.find_first_not_of ("abcdefghijklmnopqrstuvwxyz0123456789_.@$") != string::npos || isdigit ((unsigned char)name [0]) ||
            name == "fs" || name == "gs" || name == "ds" || name == "es" || name == "ss" || name == "cs") break;
        m_lines.push_back ({ name, "", s.substr (0, colon + 1) });
        s = trim (s.substr (colon + 1));
      }
      if (! s.empty ()) m_lines.push_back ({ "", lower (s), s });
    }
  }

  void layout (u64 at, bool final, std::vector <BYTE>* out, std::vector <Listed>* list)
  {
    m_final = final;
    u64 a = at;
    for (auto& l : m_lines)
    {
      m_source = l.source;
      if (! l.label.empty ()) { m_labels [l.label] = a; continue; }
      std::vector <BYTE> b;
      m_at = a;
      line (l.text, &b);
      if (out)  out->insert (out->end (), b.begin (), b.end ());
      if (list) list->push_back ({ a, b, l.source });
      a += b.size ();
    }
    m_source.clear ();
  }

  // ---- Values ----

  struct Value { long long v = 0; bool known = true, name = false; };

  struct Eval
  {
    Assembler&  a;
    const char* p;
    Value       out;

    void skip (void) { while (*p == ' ' || *p == '\t') ++p; }

    long long sum (void)
    {
      long long v = term ();
      for (skip (); *p == '+' || *p == '-'; skip ())
      {
        const char op = *p++;
        const long long t = term ();
        v = op == '+' ? v + t : v - t;
      }
      return v;
    }

    long long term (void)
    {
      skip ();
      if (*p == '-') { ++p; return -term (); }
      if (*p == '+') { ++p; return term (); }
      if (*p == '(') { ++p; const long long v = sum (); skip (); if (*p != ')') a.fail ("A ) is missing"); ++p; return v; }
      if (*p == '$') { ++p; return (long long)a.m_at; }

      string word;
      if (*p == '"') { for (++p; *p && *p != '"'; ++p) word += *p; if (! *p) a.fail ("A \" is missing"); ++p; return name (word); }
      while (isalnum ((unsigned char)*p) || *p == '_' || *p == '.' || *p == '@' || *p == '`' || *p == '{' || *p == '}')
      { if (*p != '`') word += *p; ++p; }
      if (word.empty ()) a.fail (string ("Expected a value at \"") + p + "\"");

      if ((word == "f32" || word == "f64") && *p == '(')
      {
        char* end = nullptr;
        const double d = strtod (p + 1, &end);
        if (end == p + 1 || *end != ')') a.fail ("f32() and f64() need a decimal number, e.g. f32(1.5)");
        p = end + 1;
        if (word == "f32") { const float f = (float)d; unsigned int bits; memcpy (&bits, &f, 4); return bits; }
        long long bits; memcpy (&bits, &d, 8); return bits;
      }

      auto label = a.m_labels.find (word);
      if (label != a.m_labels.end ()) { out.name = true; return (long long)label->second; }

      string digits = word;
      bool   decimal = false;
      if (digits.size () > 2 && digits [0] == '0' && digits [1] == 'x') digits.erase (0, 2);
      else if (digits.size () > 2 && digits [0] == '0' && digits [1] == 'n') { digits.erase (0, 2); decimal = true; }
      else if (digits.size () > 1 && digits.back () == 'h' && digits.find_first_not_of ("0123456789abcdef", 0) == digits.size () - 1) digits.pop_back ();
      while (digits.size () > 1 && digits [0] == '0') digits.erase (0, 1); // The debugger writes 0FFFFFFFFFFFFFFF0h

      if (! digits.empty () && digits.find_first_not_of (decimal ? "0123456789" : "0123456789abcdef") == string::npos && digits.size () <= (decimal ? 19u : 16u))
        return (long long)strtoull (digits.c_str (), nullptr, decimal ? 10 : 16);

      return name (word);
    }

    long long name (const string& word)
    {
      u64 v = 0;
      if (! a.m_o.name || ! a.m_o.name (word, &v)) a.fail ("Unknown name " + word);
      out.name = true;
      return (long long)v;
    }
  };

  Value value (const string& s)
  {
    Eval e { *this, s.c_str () };
    e.out.v = e.sum ();
    e.skip ();
    if (*e.p) fail ("Cannot read \"" + s + "\" as a value");
    return e.out;
  }

  // ---- Operands ----

  Operand operand (string s)
  {
    Operand o;
    s = trim (s);

    static const std::pair <const char*, int> sizes [] = { { "byte", 1 }, { "word", 2 }, { "dword", 4 }, { "qword", 8 },
                                                          { "xmmword", 16 }, { "oword", 16 }, { "mmword", 8 } };
    for (auto& z : sizes)
    {
      const string k = z.first;
      if (s.compare (0, k.size (), k) == 0 && s.size () > k.size () && (s [k.size ()] == ' ' || s [k.size ()] == '['))
      {
        o.size = z.second;
        s = trim (s.substr (k.size ()));
        if (s.compare (0, 3, "ptr") == 0) s = trim (s.substr (3));
        break;
      }
    }
    if (s.compare (0, 6, "short ") == 0) { o.is_short = true; s = trim (s.substr (6)); }
    else if (s.compare (0, 5, "near ") == 0) s = trim (s.substr (5));

    static const std::pair <const char*, BYTE> segments [] = { { "cs:", 0x2E }, { "ss:", 0x36 }, { "ds:", 0 }, { "es:", 0x26 },
                                                             { "fs:", 0x64 }, { "gs:", 0x65 } };
    for (auto& g : segments)
      if (s.compare (0, 3, g.first) == 0) { o.segment = g.second; s = trim (s.substr (3)); if (s.empty () || s [0] != '[') fail ("A segment needs [ ]"); }

    if (! s.empty () && s [0] == '[')
    {
      if (s.back () != ']') fail ("Not a memory operand: " + s);
      memory (s.substr (1, s.size () - 2), &o);
      return o;
    }
    if (o.size || o.segment) fail ("Expected [ ] after the size: " + s);

    if (reg_of (s, m_o.x64, &o.reg)) { o.kind = Operand::REG; return o; }

    const Value v = value (s);
    o.kind  = Operand::IMM;
    o.value = v.v;
    o.known = v.known;
    return o;
  }

  void memory (const string& inside, Operand* o)
  {
    o->kind = Operand::MEM;
    bool any_value = false, named = false;

    // Terms between + and -, with the sign
    std::vector <std::pair <int, string>> terms;
    int sign = 1, depth = 0;
    string t;
    for (char c : inside + "+")
    {
      if (c == '(') ++depth;
      if (c == ')') --depth;
      if ((c == '+' || c == '-') && depth == 0)
      {
        if (! trim (t).empty ()) terms.push_back ({ sign, trim (t) });
        else if (c == '-') { sign = -sign; continue; }
        sign = c == '-' ? -1 : 1;
        t.clear ();
        continue;
      }
      t += c;
    }

    for (auto& [s, term] : terms)
    {
      Reg r;
      const size_t star = term.find ('*');
      if (star != string::npos)
      {
        string a = trim (term.substr (0, star)), b = trim (term.substr (star + 1));
        if (! reg_of (a, m_o.x64, &r)) std::swap (a, b);
        if (! reg_of (a, m_o.x64, &r) || s < 0 || o->index >= 0) fail ("Not a valid index: " + term);
        const long long n = value (b).v;
        if (n != 1 && n != 2 && n != 4 && n != 8) fail ("The scale must be 1, 2, 4 or 8");
        o->index = r.num; o->scale = (int)n; address_register (r, o);
      }
      else if (term == "rip")
      {
        if (! m_o.x64 || s < 0 || o->rip || o->base >= 0) fail ("Not a valid use of rip");
        o->rip = true;
      }
      else if (reg_of (term, m_o.x64, &r))
      {
        if (s < 0) fail ("A register cannot be subtracted");
        if      (o->base < 0)  o->base  = r.num;
        else if (o->index < 0) o->index = r.num;
        else fail ("Too many registers: " + inside);
        address_register (r, o);
      }
      else
      {
        const Value v = value (term);
        o->value += s * v.v;
        o->known &= v.known;
        named    |= v.name;
        any_value = true;
      }
    }
    o->absolute = o->base < 0 && o->index < 0 && ! o->rip;
    if (o->absolute && ! any_value) fail ("An empty memory operand");
    (void)named;
  }

  void address_register (const Reg& r, Operand* o)
  {
    if (r.xmm || r.size < 4 || (m_o.x64 ? r.size != 8 && r.size != 4 : r.size != 4)) fail ("Not an address register");
    if (o->address_size && o->address_size != r.size) fail ("Address registers of two sizes");
    o->address_size = r.size;
    if (m_o.x64 && r.size == 4) fail ("32-bit address registers are not supported in 64-bit code");
  }

  // ---- Encoding ----

  struct Form
  {
    BYTE  lock = 0, rep = 0;
    bool  o16 = false;
    BYTE  mandatory = 0;            // 66, F2 or F3
    bool  w = false;
    std::vector <BYTE> opcode;
    bool  has_modrm = false;
    int   reg = 0;                  // ModRM.reg: a register or an opcode extension
    const Operand* rm = nullptr;    // ModRM.rm
    int   plus = -1;                // A register added to the last opcode byte
    std::vector <BYTE> imm;
    int   rel = 0;                  // 1 or 4: relative to the end, to target
    u64   target = 0;
    bool  rex8 = false, high8 = false;
  };

  BYTE m_lock = 0, m_rep = 0;

  void emit (Form& f, std::vector <BYTE>* out)
  {
    std::vector <BYTE>& b = *out;
    const Operand* rm = f.rm;
    BYTE seg = rm && rm->kind == Operand::MEM ? rm->segment : 0;

    if (m_lock) b.push_back (0xF0);
    if (m_rep)  b.push_back (m_rep);
    if (seg)    b.push_back (seg);
    if (f.o16 && f.mandatory != 0x66) b.push_back (0x66);
    if (f.mandatory) b.push_back (f.mandatory);

    int rex = 0;
    if (f.w)          rex |= 8;
    if (f.reg >= 8)   rex |= 4;
    if (f.plus >= 8)  rex |= 1;
    if (rm && rm->kind == Operand::REG && rm->reg.num >= 8) rex |= 1;
    if (rm && rm->kind == Operand::MEM && rm->base  >= 8)  rex |= 1;
    if (rm && rm->kind == Operand::MEM && rm->index >= 8)  rex |= 2;
    if (rex || f.rex8)
    {
      if (! m_o.x64) fail ("Needs a REX prefix, which 32-bit code does not have");
      if (f.high8)   fail ("ah, bh, ch and dh cannot be used with these operands");
      b.push_back ((BYTE)(0x40 | rex));
    }

    for (size_t k = 0; k < f.opcode.size (); ++k)
      b.push_back ((BYTE)(f.opcode [k] + (k + 1 == f.opcode.size () && f.plus >= 0 ? (f.plus & 7) : 0)));

    int  rip_at = -1;               // Where the displacement of a RIP-relative operand goes
    bool rip_literal = false;       // [rip+x]: x as written, rather than an address
    u64  rip_to = 0;
    if (f.has_modrm)
    {
      const int r = (f.reg & 7) << 3;
      if (rm->kind == Operand::REG) b.push_back ((BYTE)(0xC0 | r | (rm->reg.num & 7)));
      else
      {
        const Operand& m = *rm;
        auto disp32 = [&](long long v)
        {
          const long long t = m_o.x64 ? v : (long long)(int)(unsigned)v;
          if (m_final && m_o.x64 && ! fits32 (v)) fail ("The displacement does not fit in 32 bits");
          if (m_final && ! m_o.x64 && (v < INT_MIN || v > 0xFFFFFFFFll)) fail ("The displacement does not fit in 32 bits");
          BYTE x [4]; put32 (x, t); b.insert (b.end (), x, x + 4);
        };

        if (m.rip) { b.push_back ((BYTE)(0x05 | r)); rip_at = (int)b.size (); rip_literal = true; disp32 (0); }
        else if (m.absolute)
        {
          // In 64-bit code relative to the instruction, unless a segment says otherwise, or it is out of reach and a
          // 32-bit address. The same in every pass, so that the lengths do not change in the last one.
          const bool reachable = fits32 ((long long)((u64)m.value - m_at));
          if (m_o.x64 && ! m.segment && (reachable || ! fits32 (m.value)))
          {
            b.push_back ((BYTE)(0x05 | r));
            rip_at = (int)b.size ();
            rip_to = (u64)m.value;
            disp32 (0);
          }
          else if (m_o.x64) { b.push_back ((BYTE)(0x04 | r)); b.push_back (0x25); disp32 (m.value); }
          else              { b.push_back ((BYTE)(0x05 | r)); disp32 (m.value); }
        }
        else
        {
          if (m.index == 4) fail ("esp and rsp cannot be an index");
          static const int ss [] = { 0, 0, 1, 0, 2, 0, 0, 0, 3 };
          const long long v = m.value;
          if (m.base < 0)
          {
            b.push_back ((BYTE)(0x04 | r));
            b.push_back ((BYTE)(ss [m.scale] << 6 | (m.index & 7) << 3 | 5));
            disp32 (v);
          }
          else
          {
            const bool sib  = m.index >= 0 || (m.base & 7) == 4;
            const bool none = v == 0 && (m.base & 7) != 5 && m.known;
            const bool d8   = ! none && v >= -128 && v <= 127 && m.known;
            const int  mod  = none ? 0 : d8 ? 1 : 2;
            b.push_back ((BYTE)(mod << 6 | r | (sib ? 4 : m.base & 7)));
            if (sib) b.push_back ((BYTE)(ss [m.scale] << 6 | ((m.index >= 0 ? m.index : 4) & 7) << 3 | (m.base & 7)));
            if (d8) b.push_back ((BYTE)(signed char)v);
            if (mod == 2) disp32 (v);
          }
        }
      }
    }

    b.insert (b.end (), f.imm.begin (), f.imm.end ());

    if (f.rel)
    {
      const long long rel = (long long)(f.target - (m_at + b.size () + f.rel));
      if (f.rel == 1)
      {
        if (m_final && (rel < -128 || rel > 127)) fail ("The target is too far for a short jump");
        b.push_back ((BYTE)(signed char)rel);
      }
      else
      {
        if (m_final && m_o.x64 && ! fits32 (rel)) fail ("The target is more than 2 GB away");
        BYTE x [4]; put32 (x, rel); b.insert (b.end (), x, x + 4);
      }
    }

    if (rip_at >= 0 && rip_literal)
    {
      if (m_final && ! fits32 (rm->value)) fail ("The displacement does not fit in 32 bits");
      put32 (b.data () + rip_at, rm->value);
    }
    else if (rip_at >= 0)
    {
      const long long disp = (long long)(rip_to - (m_at + b.size ()));
      if (m_final && ! fits32 (disp)) fail ("The address is more than 2 GB away, and cannot be reached from here");
      put32 (b.data () + rip_at, disp);
    }
  }

  // ---- Helpers for instructions ----

  static bool is_gpr (const Operand& o) { return o.kind == Operand::REG && ! o.reg.xmm; }
  static bool is_xmm (const Operand& o) { return o.kind == Operand::REG && o.reg.xmm; }
  static bool is_mem (const Operand& o) { return o.kind == Operand::MEM; }
  static bool is_imm (const Operand& o) { return o.kind == Operand::IMM; }
  static bool is_rm  (const Operand& o) { return is_gpr (o) || is_mem (o); }

  int size_of (const Operand& o) const { return o.kind == Operand::REG ? o.reg.size : o.size; }

  // Operand size of an integer instruction, and its prefixes
  void sized (Form& f, int size, const std::vector <const Operand*>& regs)
  {
    if (size == 0) fail ("The size is not known: say byte, word, dword or qword ptr");
    if (size == 2) f.o16 = true;
    if (size == 8) { if (! m_o.x64) fail ("64-bit operands need 64-bit code"); f.w = true; }
    if (size == 16) fail ("Not an integer operand");
    for (auto r : regs)
      if (r->kind == Operand::REG) { f.rex8 |= r->reg.rex8; f.high8 |= r->reg.high8; }
  }

  static int same_size (int a, int b) { return a && b && a != b ? -1 : a ? a : b; }

  // An immediate of size bytes, which may be written signed or unsigned
  std::vector <BYTE> imm (const Operand& o, int size)
  {
    long long v = o.value;
    if (m_final && o.known && size < 8)
    {
      const long long lo = -(1ll << (size * 8 - 1)), hi = (1ll << (size * 8)) - 1;
      if (v < lo || v > hi) fail ("The value does not fit in " + std::to_string (size * 8) + " bits");
    }
    std::vector <BYTE> b ((size_t)size);
    memcpy (b.data (), &v, (size_t)size);
    return b;
  }

  // Signed value of an immediate for an operand of size bytes
  static long long as_signed (long long v, int size)
  {
    if (size >= 8) return v;
    const int bits = size * 8;
    v &= (1ll << bits) - 1;
    if (v >> (bits - 1)) v -= 1ll << bits;
    return v;
  }

  // An immediate of a 64-bit operand, which the processor extends from 32 bits
  void imm32_of_64 (const Operand& o)
  {
    if (m_final && o.known && ! fits32 (o.value)) fail ("The value does not fit in 32 bits (signed), which is the most here");
  }

  static int condition (const string& s)
  {
    static const std::pair <const char*, int> cc [] = {
      { "o", 0 }, { "no", 1 }, { "b", 2 }, { "c", 2 }, { "nae", 2 }, { "ae", 3 }, { "nb", 3 }, { "nc", 3 }, { "e", 4 }, { "z", 4 },
      { "ne", 5 }, { "nz", 5 }, { "be", 6 }, { "na", 6 }, { "a", 7 }, { "nbe", 7 }, { "s", 8 }, { "ns", 9 }, { "p", 10 }, { "pe", 10 },
      { "np", 11 }, { "po", 11 }, { "l", 12 }, { "nge", 12 }, { "ge", 13 }, { "nl", 13 }, { "le", 14 }, { "ng", 14 }, { "g", 15 }, { "nle", 15 } };
    for (auto& c : cc) if (s == c.first) return c.second;
    return -1;
  }

  // ---- Instructions ----

  void line (const string& text, std::vector <BYTE>* out)
  {
    if (text == "{orig}")
    {
      if (! m_o.orig) fail ("{orig} is only known in sk_patch");
      string why;
      if (! m_o.orig (m_at, out, &why)) fail (why);
      return;
    }

    // Mnemonic and operands
    string s = text;
    m_lock = 0; m_rep = 0;
    for (;;)
    {
      const size_t sp = s.find_first_of (" \t");
      const string first = s.substr (0, sp);
      if      (first == "lock") m_lock = 0xF0;
      else if (first == "rep" || first == "repe" || first == "repz") m_rep = 0xF3;
      else if (first == "repne" || first == "repnz") m_rep = 0xF2;
      else break;
      if (sp == string::npos) fail ("A prefix without an instruction");
      s = trim (s.substr (sp));
    }
    const size_t sp = s.find_first_of (" \t");
    const string mn = s.substr (0, sp);
    const string rest = sp == string::npos ? "" : trim (s.substr (sp));

    if (mn == "db" || mn == "dw" || mn == "dd" || mn == "dq")
    {
      const int size = mn == "db" ? 1 : mn == "dw" ? 2 : mn == "dd" ? 4 : 8;
      string item;
      for (char c : rest + ",")
      {
        if ((c == ',' || c == ' ') && ! trim (item).empty ())
        {
          Operand o; o.kind = Operand::IMM;
          const Value v = value (trim (item));
          o.value = v.v; o.known = v.known;
          const auto b = imm (o, size);
          out->insert (out->end (), b.begin (), b.end ());
          item.clear ();
        }
        else if (c != ',' && c != ' ') item += c;
      }
      if (out->empty ()) fail (mn + " needs values");
      return;
    }

    std::vector <Operand> ops;
    {
      string one;
      int    depth = 0;
      for (char c : rest)
      {
        if (c == '[' || c == '(') ++depth;
        if (c == ']' || c == ')') --depth;
        if (c == ',' && depth == 0) { ops.push_back (operand (one)); one.clear (); }
        else one += c;
      }
      if (! trim (one).empty ()) ops.push_back (operand (one));
      else if (! rest.empty ()) fail ("An operand is missing");
    }

    if (m_lock && mn != "add" && mn != "or" && mn != "adc" && mn != "sbb" && mn != "and" && mn != "sub" && mn != "xor" &&
        mn != "inc" && mn != "dec" && mn != "not" && mn != "neg" && mn != "xchg" && mn != "bts" && mn != "btr" && mn != "btc" &&
        mn != "xadd" && mn != "cmpxchg")
      fail ("lock cannot be used with " + mn);
    if (m_lock && (ops.empty () || ! is_mem (ops [0]))) fail ("lock needs a memory destination");

    if (integer (mn, ops, out)) return;
    if (branch  (mn, ops, out)) return;
    if (sse     (mn, ops, out)) return;
    fail ("Unknown instruction or operands: " + mn);
  }

  void count (const std::vector <Operand>& ops, size_t n, const string& mn)
  {
    if (ops.size () != n) fail (mn + " needs " + std::to_string (n) + " operand" + (n == 1 ? "" : "s"));
  }

  bool fixed (const string& mn, const std::vector <Operand>& ops, std::vector <BYTE>* out)
  {
    struct F { const char* name; std::vector <BYTE> b; int mode; }; // mode: 0 both, 32 or 64; string instructions take rep
    static const F list [] = {
      { "ret", { 0xC3 }, 0 }, { "nop", { 0x90 }, 0 }, { "int3", { 0xCC }, 0 }, { "leave", { 0xC9 }, 0 }, { "ud2", { 0x0F, 0x0B }, 0 },
      { "pause", { 0xF3, 0x90 }, 0 }, { "mfence", { 0x0F, 0xAE, 0xF0 }, 0 }, { "lfence", { 0x0F, 0xAE, 0xE8 }, 0 },
      { "sfence", { 0x0F, 0xAE, 0xF8 }, 0 }, { "cdq", { 0x99 }, 0 }, { "cqo", { 0x48, 0x99 }, 64 }, { "cwde", { 0x98 }, 0 },
      { "cdqe", { 0x48, 0x98 }, 64 }, { "cbw", { 0x66, 0x98 }, 0 }, { "cwd", { 0x66, 0x99 }, 0 },
      { "pushfq", { 0x9C }, 64 }, { "popfq", { 0x9D }, 64 }, { "pushfd", { 0x9C }, 32 }, { "popfd", { 0x9D }, 32 },
      { "pushf", { 0x9C }, 0 }, { "popf", { 0x9D }, 0 }, { "pushad", { 0x60 }, 32 }, { "popad", { 0x61 }, 32 },
      { "movsb", { 0xA4 }, 0 }, { "movsw", { 0x66, 0xA5 }, 0 }, { "movsd", { 0xA5 }, 0 }, { "movsq", { 0x48, 0xA5 }, 64 },
      { "stosb", { 0xAA }, 0 }, { "stosw", { 0x66, 0xAB }, 0 }, { "stosd", { 0xAB }, 0 }, { "stosq", { 0x48, 0xAB }, 64 },
      { "clc", { 0xF8 }, 0 }, { "stc", { 0xF9 }, 0 }, { "cld", { 0xFC }, 0 }, { "std", { 0xFD }, 0 } };
    if (! ops.empty ()) return false;
    for (auto& f : list)
      if (mn == f.name)
      {
        if (f.mode && f.mode != (m_o.x64 ? 64 : 32)) fail (mn + " is not valid in " + (m_o.x64 ? "64" : "32") + "-bit code");
        const bool string_op = mn.compare (0, 4, "movs") == 0 || mn.compare (0, 4, "stos") == 0;
        if (m_rep && ! string_op) fail ("rep only goes with string instructions");
        if (m_rep) out->push_back (m_rep);
        out->insert (out->end (), f.b.begin (), f.b.end ());
        return true;
      }
    return false;
  }

  bool integer (const string& mn, std::vector <Operand>& ops, std::vector <BYTE>* out)
  {
    if (fixed (mn, ops, out)) return true;
    if (m_rep) fail ("rep only goes with string instructions");

    static const char* alu [] = { "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp" };
    for (int n = 0; n < 8; ++n)
    {
      if (mn != alu [n]) continue;
      count (ops, 2, mn);
      Operand& a = ops [0]; Operand& b = ops [1];
      Form f;
      if (is_rm (a) && is_imm (b))
      {
        const int size = size_of (a);
        sized (f, size, { &a });
        f.has_modrm = true; f.rm = &a; f.reg = n;
        const long long v = as_signed (b.value, std::min (size, 8));
        if (size == 8) imm32_of_64 (b);
        if (size == 1)                                { f.opcode = { 0x80 }; f.imm = imm (b, 1); }
        else if (v >= -128 && v <= 127 && b.known)   { f.opcode = { 0x83 }; Operand c = b; c.value = v; f.imm = imm (c, 1); }
        else                                          { f.opcode = { 0x81 }; Operand c = b; if (size != 2) c.value = as_signed (b.value, 4); f.imm = imm (c, size == 2 ? 2 : 4); }
      }
      else if (is_rm (a) && is_gpr (b))
      {
        const int size = same_size (size_of (a), b.reg.size);
        if (size < 0) fail ("The operands have different sizes");
        sized (f, size, { &a, &b });
        f.opcode = { (BYTE)(n * 8 + (size == 1 ? 0 : 1)) }; f.has_modrm = true; f.rm = &a; f.reg = b.reg.num;
      }
      else if (is_gpr (a) && is_mem (b))
      {
        const int size = same_size (a.reg.size, b.size);
        if (size < 0) fail ("The operands have different sizes");
        sized (f, size, { &a });
        f.opcode = { (BYTE)(n * 8 + (size == 1 ? 2 : 3)) }; f.has_modrm = true; f.rm = &b; f.reg = a.reg.num;
      }
      else fail ("Not valid operands for " + mn);
      emit (f, out);
      return true;
    }

    if (mn == "mov")
    {
      count (ops, 2, mn);
      Operand& a = ops [0]; Operand& b = ops [1];
      Form f;
      if (is_gpr (a) && is_imm (b))
      {
        const int size = a.reg.size;
        sized (f, size, { &a });
        if (size == 8 && b.known && fits32 (b.value))
        { f.opcode = { 0xC7 }; f.has_modrm = true; f.rm = &a; f.reg = 0; f.imm = imm (b, 4); }
        else { f.opcode = { (BYTE)(size == 1 ? 0xB0 : 0xB8) }; f.plus = a.reg.num; f.imm = imm (b, size); }
      }
      else if (is_mem (a) && is_imm (b))
      {
        sized (f, a.size, { });
        if (a.size == 8) imm32_of_64 (b);
        f.opcode = { (BYTE)(a.size == 1 ? 0xC6 : 0xC7) }; f.has_modrm = true; f.rm = &a; f.reg = 0;
        f.imm = imm (b, a.size == 1 ? 1 : a.size == 2 ? 2 : 4);
      }
      else if (is_rm (a) && is_gpr (b))
      {
        const int size = same_size (size_of (a), b.reg.size);
        if (size < 0) fail ("The operands have different sizes");
        sized (f, size, { &a, &b });
        f.opcode = { (BYTE)(size == 1 ? 0x88 : 0x89) }; f.has_modrm = true; f.rm = &a; f.reg = b.reg.num;
      }
      else if (is_gpr (a) && is_mem (b))
      {
        const int size = same_size (a.reg.size, b.size);
        if (size < 0) fail ("The operands have different sizes");
        sized (f, size, { &a });
        f.opcode = { (BYTE)(size == 1 ? 0x8A : 0x8B) }; f.has_modrm = true; f.rm = &b; f.reg = a.reg.num;
      }
      else return false;
      emit (f, out);
      return true;
    }

    if (mn == "movzx" || mn == "movsx")
    {
      count (ops, 2, mn);
      Operand& a = ops [0]; Operand& b = ops [1];
      if (! is_gpr (a) || ! is_rm (b)) fail ("Not valid operands for " + mn);
      const int from = size_of (b);
      if (from != 1 && from != 2) fail (mn + " needs a byte or word source");
      if (a.reg.size <= from) fail ("The destination must be larger than the source");
      Form f;
      sized (f, a.reg.size, { &a, &b });
      f.opcode = { 0x0F, (BYTE)((mn == "movzx" ? 0xB6 : 0xBE) + (from == 2)) }; f.has_modrm = true; f.rm = &b; f.reg = a.reg.num;
      emit (f, out);
      return true;
    }

    if (mn == "movsxd")
    {
      count (ops, 2, mn);
      if (! is_gpr (ops [0]) || ops [0].reg.size != 8 || ! is_rm (ops [1]) || (size_of (ops [1]) && size_of (ops [1]) != 4))
        fail ("movsxd needs a 64-bit register and a 32-bit source");
      Form f;
      sized (f, 8, { });
      f.opcode = { 0x63 }; f.has_modrm = true; f.rm = &ops [1]; f.reg = ops [0].reg.num;
      emit (f, out);
      return true;
    }

    if (mn == "lea")
    {
      count (ops, 2, mn);
      if (! is_gpr (ops [0]) || ops [0].reg.size == 1 || ! is_mem (ops [1])) fail ("lea needs a register and a memory operand");
      Form f;
      sized (f, ops [0].reg.size, { });
      f.opcode = { 0x8D }; f.has_modrm = true; f.rm = &ops [1]; f.reg = ops [0].reg.num;
      emit (f, out);
      return true;
    }

    if (mn == "test" || mn == "xchg")
    {
      count (ops, 2, mn);
      Operand* a = &ops [0]; Operand* b = &ops [1];
      if (is_gpr (*a) && is_mem (*b)) std::swap (a, b);
      Form f;
      if (mn == "test" && is_rm (*a) && is_imm (*b))
      {
        const int size = size_of (*a);
        sized (f, size, { a });
        if (size == 8) imm32_of_64 (*b);
        f.opcode = { (BYTE)(size == 1 ? 0xF6 : 0xF7) }; f.has_modrm = true; f.rm = a; f.reg = 0;
        Operand c = *b; if (size == 8) c.value = as_signed (b->value, 4);
        f.imm = imm (c, size == 1 ? 1 : size == 2 ? 2 : 4);
      }
      else if (is_rm (*a) && is_gpr (*b))
      {
        const int size = same_size (size_of (*a), b->reg.size);
        if (size < 0) fail ("The operands have different sizes");
        sized (f, size, { a, b });
        f.opcode = { (BYTE)((mn == "test" ? 0x84 : 0x86) + (size != 1)) }; f.has_modrm = true; f.rm = a; f.reg = b->reg.num;
      }
      else fail ("Not valid operands for " + mn);
      emit (f, out);
      return true;
    }

    static const std::pair <const char*, int> unary [] = { { "inc", 0 }, { "dec", 1 }, { "not", 2 }, { "neg", 3 }, { "mul", 4 },
                                                         { "div", 6 }, { "idiv", 7 } };
    for (auto& u : unary)
    {
      if (mn != u.first) continue;
      // The debugger writes the accumulator too: mul rax,rcx
      if (u.second >= 4 && ops.size () == 2 && is_gpr (ops [0]) && ops [0].reg.num == 0 && ! ops [0].reg.high8 &&
          (! size_of (ops [1]) || size_of (ops [1]) == ops [0].reg.size))
      { if (is_mem (ops [1]) && ! ops [1].size) ops [1].size = ops [0].reg.size; ops.erase (ops.begin ()); }
      count (ops, 1, mn);
      if (! is_rm (ops [0])) fail (mn + " needs a register or memory");
      Form f;
      const int size = size_of (ops [0]);
      sized (f, size, { &ops [0] });
      const bool ff = u.second < 2;
      f.opcode = { (BYTE)(ff ? (size == 1 ? 0xFE : 0xFF) : (size == 1 ? 0xF6 : 0xF7)) }; f.has_modrm = true; f.rm = &ops [0]; f.reg = u.second;
      emit (f, out);
      return true;
    }

    if (mn == "imul")
    {
      Form f;
      if (ops.size () == 1)
      {
        if (! is_rm (ops [0])) fail ("imul needs a register or memory");
        const int size = size_of (ops [0]);
        sized (f, size, { &ops [0] });
        f.opcode = { (BYTE)(size == 1 ? 0xF6 : 0xF7) }; f.has_modrm = true; f.rm = &ops [0]; f.reg = 5;
      }
      else if (ops.size () == 2 || ops.size () == 3)
      {
        if (! is_gpr (ops [0]) || ops [0].reg.size == 1) fail ("imul needs a 16, 32 or 64-bit register first");
        Operand* src = &ops [1];
        if (ops.size () == 2 && is_imm (ops [1])) { ops.push_back (ops [1]); ops [1] = ops [0]; src = &ops [1]; }
        if (! is_rm (*src)) fail ("Not valid operands for imul");
        const int size = same_size (ops [0].reg.size, size_of (*src));
        if (size < 0) fail ("The operands have different sizes");
        sized (f, size, { &ops [0], src });
        f.has_modrm = true; f.rm = src; f.reg = ops [0].reg.num;
        if (ops.size () == 2) f.opcode = { 0x0F, 0xAF };
        else
        {
          const Operand& i = ops [2];
          if (! is_imm (i)) fail ("The third operand of imul is a value");
          if (size == 8) imm32_of_64 (i);
          const long long v = as_signed (i.value, size);
          if (v >= -128 && v <= 127 && i.known) { f.opcode = { 0x6B }; Operand c = i; c.value = v; f.imm = imm (c, 1); }
          else { f.opcode = { 0x69 }; Operand c = i; if (size != 2) c.value = as_signed (i.value, 4); f.imm = imm (c, size == 2 ? 2 : 4); }
        }
      }
      else fail ("imul needs 1 to 3 operands");
      emit (f, out);
      return true;
    }

    static const std::pair <const char*, int> shifts [] = { { "rol", 0 }, { "ror", 1 }, { "rcl", 2 }, { "rcr", 3 }, { "shl", 4 },
                                                          { "sal", 4 }, { "shr", 5 }, { "sar", 7 } };
    for (auto& x : shifts)
    {
      if (mn != x.first) continue;
      count (ops, 2, mn);
      Operand& a = ops [0]; Operand& b = ops [1];
      if (! is_rm (a)) fail (mn + " needs a register or memory");
      Form f;
      const int size = size_of (a);
      sized (f, size, { &a });
      f.has_modrm = true; f.rm = &a; f.reg = x.second;
      const BYTE one = size == 1 ? 0 : 1;
      if (is_gpr (b) && b.reg.num == 1 && b.reg.size == 1) f.opcode = { (BYTE)(0xD2 + one) };
      else if (is_imm (b) && b.known && b.value == 1)    f.opcode = { (BYTE)(0xD0 + one) };
      else if (is_imm (b))                                { f.opcode = { (BYTE)(0xC0 + one) }; f.imm = imm (b, 1); }
      else fail (mn + " shifts by cl or a value");
      emit (f, out);
      return true;
    }

    if (mn == "push" || mn == "pop")
    {
      count (ops, 1, mn);
      const bool push = mn == "push";
      Operand& a = ops [0];
      Form f;
      const int native = m_o.x64 ? 8 : 4;
      if (is_gpr (a))
      {
        if (a.reg.size != native && a.reg.size != 2) fail (mn + " needs a " + std::to_string (native * 8) + "-bit register");
        f.o16 = a.reg.size == 2;
        f.opcode = { (BYTE)(push ? 0x50 : 0x58) }; f.plus = a.reg.num;
      }
      else if (is_mem (a))
      {
        if (a.size && a.size != native && a.size != 2) fail ("Not a valid size for " + mn);
        f.o16 = a.size == 2;
        f.opcode = { (BYTE)(push ? 0xFF : 0x8F) }; f.has_modrm = true; f.rm = &a; f.reg = push ? 6 : 0;
      }
      else if (is_imm (a) && push)
      {
        const long long v = as_signed (a.value, 4);
        if (m_o.x64) imm32_of_64 (a);
        if (v >= -128 && v <= 127 && a.known) { f.opcode = { 0x6A }; Operand c = a; c.value = v; f.imm = imm (c, 1); }
        else { f.opcode = { 0x68 }; Operand c = a; c.value = v; f.imm = imm (c, 4); }
      }
      else fail ("Not a valid operand for " + mn);
      emit (f, out);
      return true;
    }

    if (mn == "ret" && ops.size () == 1 && is_imm (ops [0]))
    {
      Form f; f.opcode = { 0xC2 }; f.imm = imm (ops [0], 2);
      emit (f, out);
      return true;
    }

    if (mn == "int")
    {
      count (ops, 1, mn);
      if (! is_imm (ops [0])) fail ("int needs a number");
      if (ops [0].value == 3) out->push_back (0xCC);
      else { out->push_back (0xCD); out->push_back ((BYTE)ops [0].value); }
      return true;
    }

    if (mn == "nop" && ops.size () == 1)
    {
      if (! is_rm (ops [0]) || size_of (ops [0]) == 1) fail ("nop needs a 16 or 32-bit operand");
      Form f;
      sized (f, size_of (ops [0]), { &ops [0] });
      f.opcode = { 0x0F, 0x1F }; f.has_modrm = true; f.rm = &ops [0]; f.reg = 0;
      emit (f, out);
      return true;
    }

    static const std::pair <const char*, int> bits [] = { { "bt", 4 }, { "bts", 5 }, { "btr", 6 }, { "btc", 7 } };
    for (auto& x : bits)
    {
      if (mn != x.first) continue;
      count (ops, 2, mn);
      Operand& a = ops [0]; Operand& b = ops [1];
      if (! is_rm (a)) fail (mn + " needs a register or memory");
      Form f;
      f.has_modrm = true; f.rm = &a;
      if (is_imm (b))
      {
        sized (f, size_of (a), { &a });
        f.opcode = { 0x0F, 0xBA }; f.reg = x.second; f.imm = imm (b, 1);
      }
      else if (is_gpr (b))
      {
        const int size = same_size (size_of (a), b.reg.size);
        if (size < 0 || size == 1) fail ("Not valid operand sizes for " + mn);
        sized (f, size, { &a, &b });
        f.opcode = { 0x0F, (BYTE)(0xA3 + (x.second - 4) * 8) }; f.reg = b.reg.num;
      }
      else fail ("Not valid operands for " + mn);
      emit (f, out);
      return true;
    }

    if (mn.size () > 3 && mn.compare (0, 3, "set") == 0 && condition (mn.substr (3)) >= 0)
    {
      count (ops, 1, mn);
      if (! is_rm (ops [0]) || (size_of (ops [0]) && size_of (ops [0]) != 1)) fail (mn + " needs a byte register or memory");
      Form f;
      sized (f, 1, { &ops [0] });
      f.opcode = { 0x0F, (BYTE)(0x90 + condition (mn.substr (3))) }; f.has_modrm = true; f.rm = &ops [0]; f.reg = 0;
      emit (f, out);
      return true;
    }

    if (mn.size () > 4 && mn.compare (0, 4, "cmov") == 0 && condition (mn.substr (4)) >= 0)
    {
      count (ops, 2, mn);
      if (! is_gpr (ops [0]) || ops [0].reg.size == 1 || ! is_rm (ops [1])) fail ("Not valid operands for " + mn);
      const int size = same_size (ops [0].reg.size, size_of (ops [1]));
      if (size < 0) fail ("The operands have different sizes");
      Form f;
      sized (f, size, { &ops [0], &ops [1] });
      f.opcode = { 0x0F, (BYTE)(0x40 + condition (mn.substr (4))) }; f.has_modrm = true; f.rm = &ops [1]; f.reg = ops [0].reg.num;
      emit (f, out);
      return true;
    }

    return false;
  }

  bool branch (const string& mn, std::vector <Operand>& ops, std::vector <BYTE>* out)
  {
    const bool jmp = mn == "jmp", call = mn == "call";
    const int  cc  = mn.size () > 1 && mn [0] == 'j' && ! jmp ? condition (mn.substr (1)) : -1;
    if (! jmp && ! call && cc < 0) return false;
    count (ops, 1, mn);
    Operand& t = ops [0];
    Form f;

    if (is_imm (t))
    {
      f.target = m_o.x64 ? (u64)t.value : (u64)t.value & 0xFFFFFFFF;
      if (t.is_short)
      {
        if (call) fail ("A call cannot be short");
        f.opcode = { (BYTE)(jmp ? 0xEB : 0x70 + cc) }; f.rel = 1;
      }
      else
      {
        f.opcode = jmp ? std::vector <BYTE> { 0xE9 } : call ? std::vector <BYTE> { 0xE8 } : std::vector <BYTE> { 0x0F, (BYTE)(0x80 + cc) };
        f.rel = 4;
      }
    }
    else if (cc < 0 && is_rm (t))
    {
      const int native = m_o.x64 ? 8 : 4;
      if (size_of (t) && size_of (t) != native) fail (mn + " through a register or memory needs " + std::to_string (native * 8) + " bits");
      f.opcode = { 0xFF }; f.has_modrm = true; f.rm = &t; f.reg = call ? 2 : 4;
    }
    else fail ("Not a valid target for " + mn);
    emit (f, out);
    return true;
  }

  // SSE: kind 0 xmm, xmm/m; 1 with imm8; 2 load/store pair; 3 xmm, r/m (W by size); 4 r, xmm/m (W by size)
  struct Sse { string name; BYTE pre; BYTE map; BYTE op; int kind; int msize; BYTE store; };

  bool sse (const string& mn, std::vector <Operand>& ops, std::vector <BYTE>* out)
  {
    static std::vector <Sse> table;
    if (table.empty ())
    {
      struct Arith { const char* name; BYTE op; bool ss, sd, ps, pd; };
      static const Arith arith [] = {
        { "sqrt", 0x51, 1, 1, 1, 1 }, { "rsqrt", 0x52, 1, 0, 1, 0 }, { "rcp", 0x53, 1, 0, 1, 0 }, { "and", 0x54, 0, 0, 1, 1 },
        { "andn", 0x55, 0, 0, 1, 1 }, { "or", 0x56, 0, 0, 1, 1 }, { "xor", 0x57, 0, 0, 1, 1 }, { "add", 0x58, 1, 1, 1, 1 },
        { "mul", 0x59, 1, 1, 1, 1 }, { "sub", 0x5C, 1, 1, 1, 1 }, { "min", 0x5D, 1, 1, 1, 1 }, { "div", 0x5E, 1, 1, 1, 1 },
        { "max", 0x5F, 1, 1, 1, 1 }, { "unpckl", 0x14, 0, 0, 1, 1 }, { "unpckh", 0x15, 0, 0, 1, 1 } };
      for (auto& a : arith)
      {
        if (a.ss) table.push_back ({ string (a.name) + "ss", 0xF3, 1, a.op, 0, 4,  0 });
        if (a.sd) table.push_back ({ string (a.name) + "sd", 0xF2, 1, a.op, 0, 8,  0 });
        if (a.ps) table.push_back ({ string (a.name) + "ps", 0,    1, a.op, 0, 16, 0 });
        if (a.pd) table.push_back ({ string (a.name) + "pd", 0x66, 1, a.op, 0, 16, 0 });
      }
      static const Sse more [] = {
        { "movss", 0xF3, 1, 0x10, 2, 4, 0x11 }, { "movsd", 0xF2, 1, 0x10, 2, 8, 0x11 }, { "movups", 0, 1, 0x10, 2, 16, 0x11 },
        { "movupd", 0x66, 1, 0x10, 2, 16, 0x11 }, { "movaps", 0, 1, 0x28, 2, 16, 0x29 }, { "movapd", 0x66, 1, 0x28, 2, 16, 0x29 },
        { "movdqa", 0x66, 1, 0x6F, 2, 16, 0x7F }, { "movdqu", 0xF3, 1, 0x6F, 2, 16, 0x7F }, { "movlps", 0, 1, 0x12, 2, 8, 0x13 },
        { "movhps", 0, 1, 0x16, 2, 8, 0x17 }, { "movlpd", 0x66, 1, 0x12, 2, 8, 0x13 }, { "movhpd", 0x66, 1, 0x16, 2, 8, 0x17 },
        { "movhlps", 0, 1, 0x12, 0, -1, 0 }, { "movlhps", 0, 1, 0x16, 0, -1, 0 },
        { "comiss", 0, 1, 0x2F, 0, 4, 0 }, { "comisd", 0x66, 1, 0x2F, 0, 8, 0 }, { "ucomiss", 0, 1, 0x2E, 0, 4, 0 },
        { "ucomisd", 0x66, 1, 0x2E, 0, 8, 0 },
        { "cvtss2sd", 0xF3, 1, 0x5A, 0, 4, 0 }, { "cvtsd2ss", 0xF2, 1, 0x5A, 0, 8, 0 }, { "cvtps2pd", 0, 1, 0x5A, 0, 8, 0 },
        { "cvtpd2ps", 0x66, 1, 0x5A, 0, 16, 0 }, { "cvtdq2ps", 0, 1, 0x5B, 0, 16, 0 }, { "cvtps2dq", 0x66, 1, 0x5B, 0, 16, 0 },
        { "cvttps2dq", 0xF3, 1, 0x5B, 0, 16, 0 }, { "cvtdq2pd", 0xF3, 1, 0xE6, 0, 8, 0 }, { "cvttpd2dq", 0x66, 1, 0xE6, 0, 16, 0 },
        { "cvtsi2ss", 0xF3, 1, 0x2A, 3, 0, 0 }, { "cvtsi2sd", 0xF2, 1, 0x2A, 3, 0, 0 },
        { "cvttss2si", 0xF3, 1, 0x2C, 4, 4, 0 }, { "cvtss2si", 0xF3, 1, 0x2D, 4, 4, 0 }, { "cvttsd2si", 0xF2, 1, 0x2C, 4, 8, 0 },
        { "cvtsd2si", 0xF2, 1, 0x2D, 4, 8, 0 }, { "movmskps", 0, 1, 0x50, 4, -1, 0 }, { "movmskpd", 0x66, 1, 0x50, 4, -1, 0 },
        { "shufps", 0, 1, 0xC6, 1, 16, 0 }, { "shufpd", 0x66, 1, 0xC6, 1, 16, 0 }, { "cmpps", 0, 1, 0xC2, 1, 16, 0 },
        { "cmppd", 0x66, 1, 0xC2, 1, 16, 0 }, { "cmpss", 0xF3, 1, 0xC2, 1, 4, 0 }, { "cmpsd", 0xF2, 1, 0xC2, 1, 8, 0 },
        { "pshufd", 0x66, 1, 0x70, 1, 16, 0 }, { "roundss", 0x66, 3, 0x0A, 1, 4, 0 }, { "roundsd", 0x66, 3, 0x0B, 1, 8, 0 },
        { "roundps", 0x66, 3, 0x08, 1, 16, 0 }, { "insertps", 0x66, 3, 0x21, 1, 4, 0 }, { "blendps", 0x66, 3, 0x0C, 1, 16, 0 },
        { "pxor", 0x66, 1, 0xEF, 0, 16, 0 }, { "por", 0x66, 1, 0xEB, 0, 16, 0 }, { "pand", 0x66, 1, 0xDB, 0, 16, 0 },
        { "pandn", 0x66, 1, 0xDF, 0, 16, 0 }, { "paddd", 0x66, 1, 0xFE, 0, 16, 0 }, { "paddq", 0x66, 1, 0xD4, 0, 16, 0 },
        { "psubd", 0x66, 1, 0xFA, 0, 16, 0 }, { "psubq", 0x66, 1, 0xFB, 0, 16, 0 }, { "pcmpeqd", 0x66, 1, 0x76, 0, 16, 0 },
        { "pcmpgtd", 0x66, 1, 0x66, 0, 16, 0 }, { "punpckldq", 0x66, 1, 0x62, 0, 16, 0 }, { "pmulld", 0x66, 2, 0x40, 0, 16, 0 },
        { "pminsd", 0x66, 2, 0x39, 0, 16, 0 }, { "pmaxsd", 0x66, 2, 0x3D, 0, 16, 0 }, { "ptest", 0x66, 2, 0x17, 0, 16, 0 } };
      for (auto& m : more) table.push_back (m);
    }

    // movd and movq, which also move between general registers and xmm registers
    if (mn == "movd" || mn == "movq")
    {
      count (ops, 2, mn);
      Operand& a = ops [0]; Operand& b = ops [1];
      const int size = mn == "movd" ? 4 : 8;
      Form f;
      f.mandatory = 0x66; f.has_modrm = true;
      if (mn == "movq" && is_xmm (a) && (is_xmm (b) || (is_mem (b) && (! b.size || b.size == 8))))
      { f.mandatory = 0xF3; f.opcode = { 0x0F, 0x7E }; f.reg = a.reg.num; f.rm = &b; }
      else if (mn == "movq" && is_mem (a) && is_xmm (b))
      { f.opcode = { 0x0F, 0xD6 }; f.reg = b.reg.num; f.rm = &a; if (a.size && a.size != 8) fail ("movq moves a qword"); }
      else if (is_xmm (a) && is_rm (b))
      {
        if (size_of (b) && size_of (b) != size) fail (mn + " moves " + (size == 4 ? "a dword" : "a qword"));
        f.opcode = { 0x0F, 0x6E }; f.reg = a.reg.num; f.rm = &b;
      }
      else if (is_rm (a) && is_xmm (b))
      {
        if (size_of (a) && size_of (a) != size) fail (mn + " moves " + (size == 4 ? "a dword" : "a qword"));
        f.opcode = { 0x0F, 0x7E }; f.reg = b.reg.num; f.rm = &a;
      }
      else fail ("Not valid operands for " + mn);
      if (size == 8 && f.mandatory == 0x66 && f.opcode [1] != 0xD6) { if (! m_o.x64) fail ("movq with a general register needs 64-bit code"); f.w = true; }
      emit (f, out);
      return true;
    }

    // Comparisons by name, as the debugger writes them: cmpltss xmm0,xmm1 is cmpss xmm0,xmm1,1
    static const char* predicates [] = { "eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord" };
    for (int p = 0; p < 8; ++p)
    {
      const string k = string ("cmp") + predicates [p];
      if (mn.size () != k.size () + 2 || mn.compare (0, k.size (), k) != 0) continue;
      const string suffix = mn.substr (k.size ());
      if (suffix != "ss" && suffix != "sd" && suffix != "ps" && suffix != "pd") continue;
      Operand i; i.kind = Operand::IMM; i.value = p;
      ops.push_back (i);
      return sse ("cmp" + suffix, ops, out);
    }

    for (auto& e : table)
    {
      if (mn != e.name) continue;
      Form f;
      f.mandatory = e.pre;
      f.opcode = e.map == 1 ? std::vector <BYTE> { 0x0F, e.op } : std::vector <BYTE> { 0x0F, (BYTE)(e.map == 2 ? 0x38 : 0x3A), e.op };
      f.has_modrm = true;
      auto check_size = [&](const Operand& m)
      {
        if (e.msize < 0 && is_mem (m)) fail (mn + " only takes registers");
        if (is_mem (m) && m.size && e.msize > 0 && m.size != e.msize) fail (mn + " reads " + std::to_string (e.msize) + " bytes of memory");
      };

      if (e.kind == 0 || e.kind == 1)
      {
        count (ops, e.kind == 1 ? 3 : 2, mn);
        if (! is_xmm (ops [0]) || ! (is_xmm (ops [1]) || is_mem (ops [1]))) fail ("Not valid operands for " + mn);
        check_size (ops [1]);
        f.reg = ops [0].reg.num; f.rm = &ops [1];
        if (e.kind == 1) { if (! is_imm (ops [2])) fail ("The last operand of " + mn + " is a value"); f.imm = imm (ops [2], 1); }
      }
      else if (e.kind == 2)
      {
        count (ops, 2, mn);
        if (is_xmm (ops [0]) && (is_xmm (ops [1]) || is_mem (ops [1]))) { check_size (ops [1]); f.reg = ops [0].reg.num; f.rm = &ops [1]; }
        else if (is_mem (ops [0]) && is_xmm (ops [1])) { check_size (ops [0]); f.reg = ops [1].reg.num; f.rm = &ops [0]; f.opcode.back () = e.store; }
        else fail ("Not valid operands for " + mn);
      }
      else if (e.kind == 3)
      {
        count (ops, 2, mn);
        if (! is_xmm (ops [0]) || ! is_rm (ops [1])) fail ("Not valid operands for " + mn);
        const int size = size_of (ops [1]);
        if (size != 4 && size != 8) fail (mn + " needs a 32 or 64-bit source: say dword or qword ptr");
        if (size == 8) { if (! m_o.x64) fail ("A 64-bit source needs 64-bit code"); f.w = true; }
        f.reg = ops [0].reg.num; f.rm = &ops [1];
      }
      else
      {
        count (ops, 2, mn);
        if (! is_gpr (ops [0]) || (ops [0].reg.size != 4 && ops [0].reg.size != 8) || ! (is_xmm (ops [1]) || is_mem (ops [1])))
          fail ("Not valid operands for " + mn);
        check_size (ops [1]);
        if (ops [0].reg.size == 8) f.w = true;
        f.reg = ops [0].reg.num; f.rm = &ops [1];
      }
      emit (f, out);
      return true;
    }
    return false;
  }
};

static bool assemble (const Options& o, const string& text, u64 at, std::vector <BYTE>* out, std::vector <Listed>* list, string* why)
{
  Assembler a (o);
  out->clear ();
  if (list) list->clear ();
  return a.run (text, at, out, list, why);
}

} // namespace x86
