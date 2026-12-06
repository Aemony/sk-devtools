// Tests mcp/x86.inl without a game: the assembler against the debugger engine (Disassembler in memory.inl), the
// decoder's lengths against the debugger engine's over whole modules, and moving instructions. asm.cmd builds and runs it.
//
// 64-bit code is decoded in a copy of this exe and of 64-bit system DLLs, 32-bit code in copies of SysWOW64's DLLs.
// Nothing runs the code.

#define SK_MCP_NO_MAIN
#include "../server.cpp"

static int g_failures = 0, g_checks = 0;

static void check (const string& what, bool ok, const string& detail = "")
{
  ++g_checks;
  if (! ok) { ++g_failures; printf ("FAIL  %s  %s\n", what.c_str (), detail.c_str ()); }
}

// Lower case, one space at most, and numbers in one form, so that "0FFh" and "0xff" compare equal
static string normal (const string& s)
{
  string t, out;
  for (char c : s) t += (char)tolower ((unsigned char)c);
  for (size_t i = 0; i < t.size ();)
  {
    if (isalnum ((unsigned char)t [i]))
    {
      size_t j = i;
      while (j < t.size () && (isalnum ((unsigned char)t [j]) || t [j] == '`')) ++j;
      string w;
      for (char c : t.substr (i, j - i)) if (c != '`') w += c;
      string d = w;
      if (d.size () > 2 && d [0] == '0' && d [1] == 'x') d.erase (0, 2);
      else if (d.size () > 1 && d.back () == 'h') d.pop_back ();
      if (! d.empty () && d.find_first_not_of ("0123456789abcdef") == string::npos && isdigit ((unsigned char)w [0]))
      {
        while (d.size () > 1 && d [0] == '0') d.erase (0, 1);
        w = d;
      }
      out += w;
      i = j;
    }
    else if (t [i] == ' ' || t [i] == '\t')
    {
      if (! out.empty () && out.back () != ' ' && out.back () != ',') out += ' ';
      ++i;
    }
    else { if (t [i] == ',' && ! out.empty () && out.back () == ' ') out.pop_back (); out += t [i++]; }
  }
  while (! out.empty () && out.back () == ' ') out.pop_back ();
  // "ds:" is how the debugger writes absolute addresses in 32-bit code, without a prefix
  for (size_t p; (p = out.find ("ds:")) != string::npos;) out.erase (p, 3);
  return out;
}

static Reader reader_of (const Image& i)
{
  Reader r;
  r.process = GetCurrentProcess ();
  r.x64     = i.x64;
  r.mods    = { { L"test", "exe", i.base, i.size } };
  return r;
}

static x86::Options options (const Image& i)
{
  x86::Options o;
  o.x64  = i.x64;
  o.name = [&i](const string& n, u64* v) { if (n != "exe") return false; *v = i.base; return true; };
  return o;
}

static u64 code_rva (const Image& i)
{
  for (auto& s : i.sections) if (s.code && s.size > 0x10000) return s.rva + 0x100;
  throw Error { "No code section" };
}

// Each line is assembled in a slot of its own in a copy of the image, decoded by the debugger engine, compared with the
// line, and assembled again from what the engine wrote: the bytes must be the same
static void round_trip (const Image& base, const std::vector <string>& lines, const char* arch)
{
  Image  img = base;
  const Reader r = reader_of (img);
  const u64 start = code_rva (img);
  std::vector <std::vector <BYTE>> bytes (lines.size ());

  memset (img.b.data () + start, 0xCC, lines.size () * 64);
  for (size_t k = 0; k < lines.size (); ++k)
  {
    string why;
    const u64 at = img.base + start + k * 64;
    if (! x86::assemble (options (img), lines [k], at, &bytes [k], nullptr, &why)) { check (string (arch) + " assemble: " + lines [k], false, why); continue; }
    memcpy (img.b.data () + start + k * 64, bytes [k].data (), bytes [k].size ());
  }

  Disassembler d (img, r);
  for (size_t k = 0; k < lines.size (); ++k)
  {
    if (bytes [k].empty ()) continue;
    const u64 at = img.base + start + k * 64;
    Disassembler::Line l;
    try { l = d.line (at); }
    catch (const Error& e) { check (string (arch) + " decode: " + lines [k], false, e.text); continue; }

    const string got = hex_bytes (bytes [k].data (), bytes [k].size ());
    check (string (arch) + " length: " + lines [k], l.bytes.size () == bytes [k].size (), got + " -> " + l.text);
    check (string (arch) + " text: " + lines [k], normal (l.text) == normal (lines [k]), got + " -> " + l.text);

    std::vector <BYTE> again;
    string why;
    const bool ok = x86::assemble (options (img), l.text, at, &again, nullptr, &why);
    check (string (arch) + " again: " + l.text, ok && again == bytes [k], ok ? got + " vs " + hex_bytes (again.data (), again.size ()) : why);

    x86::Insn in;
    check (string (arch) + " own decoder: " + lines [k], x86::decode (bytes [k].data (), bytes [k].size (), img.x64, &in, &why) &&
           in.length == (int)bytes [k].size (), why);
  }
}

// Lines that must not assemble
static void refused (const Image& img, const std::vector <string>& lines, const char* arch)
{
  for (auto& line : lines)
  {
    std::vector <BYTE> b;
    string why;
    check (string (arch) + " refuses: " + line, ! x86::assemble (options (img), line, img.base + code_rva (img), &b, nullptr, &why),
           hex_bytes (b.data (), b.size ()));
  }
}

// The decoder against the debugger engine, instruction by instruction, from each start until most instructions or a ret
static void sweep (const Image& img, const std::vector <u64>& starts, int most, const char* what)
{
  const Reader r = reader_of (img);
  Disassembler d (img, r);
  int compared = 0, differ = 0;
  for (u64 s : starts)
  {
    u64 at = s;
    for (int n = 0; n < most && at < img.size; ++n)
    {
      x86::Insn in;
      string    why;
      Disassembler::Line l;
      try { l = d.line (img.base + at); } catch (const Error&) { break; }
      if (l.text.find ("???") != string::npos) break;
      const bool mine = x86::decode (img.b.data () + at, (size_t)(img.size - at), img.x64, &in, &why);
      ++compared;
      if (! mine || in.length != (int)l.bytes.size ())
      {
        if (++differ <= 15)
          printf ("      %s %s: %s  debugger %zu, decoder %s\n", what, r.text (img.base + at).c_str (),
                  l.text.c_str (), l.bytes.size (), mine ? std::to_string (in.length).c_str () : why.c_str ());
        break;
      }
      at += in.length;
      if (l.text.compare (0, 3, "ret") == 0 || l.text.compare (0, 3, "jmp") == 0 || l.text.compare (0, 4, "int ") == 0) break;
    }
  }
  printf ("      %s: %d instructions compared, %d differ\n", what, compared, differ);
  check (string ("decoder lengths in ") + what, differ == 0 && compared > 1000, std::to_string (differ) + " of " + std::to_string (compared));
}

static std::vector <u64> function_starts (const Image& i, size_t most)
{
  std::vector <u64> list;
  for (u64 e = i.exceptions; e + 12 <= i.exceptions + i.exceptions_size && list.size () < most; e += 12)
    if (const DWORD b = i.at <DWORD> (e)) list.push_back (b);
  return list;
}

static std::vector <u64> exports_of (const Image& i, size_t most)
{
  std::vector <u64> list;
  const u64 pe = i.at <DWORD> (0x3C), dirs = pe + 24 + (i.x64 ? 112 : 96);
  const u64 ex = i.at <DWORD> (dirs);
  if (! ex) return list;
  const DWORD n = i.at <DWORD> (ex + 20), table = i.at <DWORD> (ex + 28);
  for (DWORD k = 0; k < n && list.size () < most; ++k)
  {
    const DWORD rva = i.at <DWORD> (table + k * 4);
    const Section* s = i.section (rva);
    if (s && s->code) list.push_back (rva);
  }
  return list;
}

static void relocation (const Image& img64)
{
  const u64 a = img64.base + code_rva (img64), target = img64.base + 0x2000;
  string why;

  auto moved = [&](const std::vector <BYTE>& b, bool x64, u64 from, u64 to, std::vector <BYTE>* out, x86::Insn* d)
  {
    string w;
    if (! x86::decode (b.data (), b.size (), x64, d, &w)) { why = w; return false; }
    return x86::relocate (b.data (), *d, x64, from, to, out, &why);
  };

  struct Case { const char* name; string code; bool vex; };
  // RIP-relative: legacy, with an immediate after the displacement, VEX and EVEX
  std::vector <std::pair <string, std::vector <BYTE>>> rip;
  std::vector <BYTE> b;
  x86::assemble (options (img64), "mov rax,qword ptr [exe+0x2000]", a, &b, nullptr, &why);       rip.push_back ({ "mov", b });
  x86::assemble (options (img64), "cmp dword ptr [exe+0x2000],12345678h", a, &b, nullptr, &why); rip.push_back ({ "cmp imm32", b });
  x86::assemble (options (img64), "mov byte ptr [exe+0x2000],1", a, &b, nullptr, &why);          rip.push_back ({ "mov imm8", b });
  {
    std::vector <BYTE> v = { 0xC5, 0xFA, 0x10, 0x05, 0, 0, 0, 0 };              // vmovss xmm0, [rip+x]
    x86::put32 (v.data () + 4, (long long)(target - (a + v.size ())));
    rip.push_back ({ "VEX vmovss", v });
    std::vector <BYTE> e = { 0x62, 0xF1, 0x7C, 0x48, 0x10, 0x05, 0, 0, 0, 0 };  // vmovups zmm0, [rip+x]
    x86::put32 (e.data () + 6, (long long)(target - (a + e.size ())));
    rip.push_back ({ "EVEX vmovups", e });
    std::vector <BYTE> c = { 0xC4, 0xE3, 0x79, 0x0A, 0x05, 0, 0, 0, 0, 0x01 }; // vroundss xmm0, xmm0, [rip+x], 1
    x86::put32 (c.data () + 5, (long long)(target - (a + c.size ())));
    rip.push_back ({ "VEX with imm8", c });
  }
  for (auto& [name, bytes] : rip)
  {
    for (long long by : { 0x10000ll, -0x10000ll, 0x70000000ll })
    {
      std::vector <BYTE> out;
      x86::Insn d, d2;
      const bool ok = moved (bytes, true, a, a + by, &out, &d);
      string w;
      check (string ("relocate RIP-relative ") + name, ok && d.rip && x86::decode (out.data (), out.size (), true, &d2, &w) &&
             x86::rip_target (out.data (), d2, a + by) == target && out.size () == bytes.size (), why);
    }
    std::vector <BYTE> out;
    x86::Insn d;
    check (string ("relocate RIP-relative out of reach: ") + name, ! moved (bytes, true, a, a + 0x90000000ll, &out, &d));
  }

  // Branches: short ones become near
  for (bool x64 : { true, false })
  {
    const u64 from = x64 ? a : 0x401000, to = x64 ? a + 0x123456 : 0x7F000000;
    struct Br { std::vector <BYTE> b; size_t size; } list [] = {
      { { 0x74, 0x10 }, 6 }, { { 0xEB, 0xF0 }, 5 }, { { 0xE8, 0x00, 0x01, 0x00, 0x00 }, 5 }, { { 0xE9, 0x00, 0xF0, 0xFF, 0xFF }, 5 },
      { { 0x0F, 0x8C, 0x10, 0x00, 0x00, 0x00 }, 6 } };
    for (auto& x : list)
    {
      std::vector <BYTE> out;
      x86::Insn d, d2;
      string w;
      const bool ok = moved (x.b, x64, from, to, &out, &d);
      check (string ("relocate branch ") + hex_bytes (x.b.data (), x.b.size ()) + (x64 ? " x64" : " x86"),
             ok && out.size () == x.size && x86::decode (out.data (), out.size (), x64, &d2, &w) &&
             x86::branch_target (out.data (), d2, to, x64) == x86::branch_target (x.b.data (), d, from, x64) &&
             (d.rel_size == 4 || d2.cc == d.cc), why);
    }
    std::vector <BYTE> out;
    x86::Insn d;
    check (string ("loop refused") + (x64 ? " x64" : " x86"), ! moved ({ 0xE2, 0x10 }, x64, from, to, &out, &d));
  }

  // Absolute operands of 32-bit code stay as they are
  {
    std::vector <BYTE> abs = { 0xA1, 0x00, 0x20, 0x40, 0x00 }, out; // mov eax, [00402000]
    x86::Insn d;
    check ("relocate absolute x86", moved (abs, false, 0x401000, 0x7F000000, &out, &d) && out == abs);
  }

  // {orig} in the assembler, with labels around it
  {
    x86::Options o = options (img64);
    const std::vector <BYTE> orig = rip [0].second;
    o.orig = [&](u64 at, std::vector <BYTE>* out, string* w)
    {
      x86::Insn d;
      if (! x86::decode (orig.data (), orig.size (), true, &d, w)) return false;
      return x86::relocate (orig.data (), d, true, a, at, out, w);
    };
    std::vector <BYTE> stub;
    std::vector <x86::Listed> list;
    const u64 at = a + 0x50000;
    const bool ok = x86::assemble (o, "test ecx,ecx\nje skip\n{orig}\nskip: jmp exe+0x1000", at, &stub, &list, &why);
    x86::Insn d;
    string w;
    const size_t orig_at = ok && list.size () > 2 ? (size_t)(list [2].at - at) : 0;
    check ("{orig} in a stub", ok && list.size () == 4 && x86::decode (stub.data () + orig_at, stub.size () - orig_at, true, &d, &w) &&
           x86::rip_target (stub.data () + orig_at, d, list [2].at) == target, why);
  }
}

int main (void)
{
  SetConsoleOutputCP (CP_UTF8);
  choose_debuggers ();

  try
  {
    const Reader self = [] { Reader r; r.process = GetCurrentProcess (); r.mods = mapped (GetCurrentProcessId ()); return r; } ();
    const Image  exe  = live_image (self, self.mods [0]);

    wchar_t sys [MAX_PATH], wow [MAX_PATH];
    GetSystemDirectoryW (sys, MAX_PATH);
    GetSystemWow64DirectoryW (wow, MAX_PATH);
    const Image kernel32 = file_image (wstring (wow) + L"\\kernel32.dll");

    round_trip (exe, {
      "mov eax,dword ptr [rcx+18h]", "mov qword ptr [rsp+20h],rbx", "mov rax,qword ptr [exe+0x2000]", "movss xmm0,dword ptr [exe+0x2010]",
      "mov byte ptr [rax],1", "mov word ptr [rax+rbx*2+10h],1234h", "mov r12d,dword ptr [r13]", "mov rax,123456789ABCDEFh",
      "mov ecx,0FFFFFFFFh", "mov rcx,0FFFFFFFFFFFFFFFFh", "mov qword ptr [rbp-8],rax", "mov eax,dword ptr [rax+rcx*4-10h]",
      "mov qword ptr [r12],rax", "mov dword ptr [exe+0x2000],1", "mov r8b,byte ptr [rsi]", "mov sil,al", "mov rax,qword ptr gs:[30h]",
      "lea rcx,[rsp+20h]", "lea rax,[exe+0x1234]", "lea r9,[r10+r11*8+100h]",
      "add rsp,28h", "sub rsp,1000h", "and eax,0FFFFFFF0h", "and rax,0FFFFFFFFFFFFFFF0h", "or byte ptr [rax+1],80h", "cmp byte ptr [rcx+r8],0",
      "cmp dword ptr [exe+0x2000],2", "adc eax,ebx", "sbb rax,qword ptr [rdx]", "xor eax,eax", "xor r8d,r8d", "add word ptr [rax],5",
      "test al,al", "test byte ptr [rax+10h],80h", "test rcx,rdx", "test eax,10000h",
      "imul eax,ecx,64h", "imul rax,qword ptr [rcx]", "imul ecx,edx,12345h", "mul rax,rcx", "div eax,dword ptr [rsp+8]", "idiv rax,r8",
      "movzx eax,byte ptr [rcx]", "movzx eax,word ptr [rcx+2]", "movsx rax,word ptr [rdx]", "movsxd rax,dword ptr [rcx+4]", "movzx r9d,al",
      "shl eax,2", "sar rdx,1", "shr ecx,cl", "rol byte ptr [rax],3", "ror r10,7",
      "push rbx", "push r12", "pop rdi", "push 10h", "push 12345h", "push qword ptr [rax]",
      "call exe+0x1000", "jmp exe+0x1000", "je exe+0x1000", "jne exe+0x1000", "jg exe+0x1000", "call qword ptr [exe+0x2000]", "call rax",
      "jmp qword ptr [rax+8]", "jmp r11",
      "ret", "ret 8", "nop", "int 3", "nop dword ptr [rax+rax]", "cmove eax,ecx", "cmovl rax,qword ptr [rcx]", "setne al", "setg byte ptr [rax]",
      "inc dword ptr [rax]", "dec r9", "neg eax", "not rcx", "bt eax,3", "bts qword ptr [rax],rcx", "lock inc dword ptr [rax]",
      "lock add qword ptr [rcx],rax", "cdqe", "cqo", "cdq", "pushfq", "popfq", "pause", "mfence",
      "movss xmm1,xmm2", "movss dword ptr [rbx+10h],xmm1", "movsd xmm0,mmword ptr [rax]", "movsd mmword ptr [rax+8],xmm15",
      "addss xmm0,dword ptr [rcx]", "mulss xmm0,xmm1", "subsd xmm2,xmm3", "divss xmm9,xmm10", "minps xmm1,xmm2", "maxss xmm0,dword ptr [exe+0x2010]",
      "sqrtss xmm0,xmm0", "andps xmm0,xmmword ptr [exe+0x2020]", "xorps xmm0,xmm0", "orpd xmm1,xmm2",
      "cvtsi2ss xmm0,eax", "cvtsi2sd xmm0,rax", "cvtsi2ss xmm1,dword ptr [rsp+4]", "cvttss2si eax,xmm0", "cvttsd2si rax,xmm1",
      "cvtss2sd xmm0,xmm1", "cvtsd2ss xmm0,xmm1", "cvtdq2ps xmm0,xmm1", "cvttps2dq xmm0,xmm1",
      "comiss xmm0,dword ptr [exe+0x2010]", "ucomisd xmm0,xmm1", "comisd xmm3,mmword ptr [rax]",
      "movaps xmmword ptr [rsp+20h],xmm6", "movups xmm0,xmmword ptr [rax]", "movdqu xmm1,xmmword ptr [rcx]", "movdqa xmmword ptr [rcx],xmm2",
      "movd xmm0,eax", "movd eax,xmm0", "movq rax,xmm0", "movq xmm0,rax", "movq xmm0,mmword ptr [rax]", "movq mmword ptr [rax],xmm0",
      "movd xmm0,dword ptr [rcx]", "shufps xmm0,xmm0,0", "shufps xmm1,xmm2,1Bh", "pxor xmm0,xmm0", "pand xmm1,xmm2", "paddd xmm0,xmm1",
      "pshufd xmm0,xmm1,0E4h", "unpcklps xmm0,xmm1", "movhlps xmm0,xmm1", "cmpltss xmm0,xmm1", "cmpneqps xmm2,xmmword ptr [rax]", "roundss xmm0,xmm1,1",
      "insertps xmm0,xmm1,10h", "pmulld xmm0,xmm1", "movmskps eax,xmm0" }, "x64");

    round_trip (kernel32, {
      "mov eax,dword ptr [ecx+18h]", "push ebp", "mov ebp,esp", "sub esp,10h", "mov dword ptr [ebp-4],eax", "call exe+0x1000",
      "jmp exe+0x1000", "jne exe+0x1000", "jmp dword ptr [exe+0x2000]", "mov eax,dword ptr [exe+0x2000]", "mov dword ptr [exe+0x2000],5",
      "movss xmm0,dword ptr [eax]", "cvtsi2ss xmm0,dword ptr [esp+4]", "push 12345678h", "pop esi", "ret 0Ch", "pushad", "popfd",
      "lea eax,[ecx+edx*4+8]", "mov ah,byte ptr [eax]", "movzx eax,ah", "xor eax,eax", "add esp,0Ch", "mov eax,dword ptr fs:[18h]",
      "movss dword ptr [exe+0x2010],xmm0", "call dword ptr [eax+8]", "mov eax,0FFFFFFFFh", "add eax,dword ptr [exe+0x2000]" }, "x86");

    refused (exe, { "mov ah,sil", "mov eax,dword ptr [12345678abcdh]", "jmp short exe+0x100000", "frob eax", "mov eax,ebx,ecx",
                    "add rax,123456789h", "mov byte ptr [rax],300h", "movss xmm0,qword ptr [rax]", "mov [rax],1", "{orig}", "x: x: nop",
                    "rep add eax,1", "lock mov eax,1", "mov eax,unknownname" }, "x64");
    refused (kernel32, { "mov rax,1", "mov r8d,1", "push rax", "mov eax,dword ptr [rax]" }, "x86");

    // Labels, comments, ; between instructions, data
    {
      std::vector <BYTE> b;
      std::vector <x86::Listed> list;
      string why;
      const u64 at = exe.base + code_rva (exe);
      const bool ok = x86::assemble (options (exe), "top: dec ecx # count down\njnz top ; ret // done\ndb 90 90h\ndd f32(1.5)\ndq exe+10", at, &b, &list, &why);
      const u64 ten = exe.base + 0x10;
      check ("labels and data", ok && hex_bytes (b.data (), b.size ()) == "ffc90f85f8ffffffc39090" "0000c03f" + hex_bytes ((const BYTE *)&ten, 8),
             hex_bytes (b.data (), b.size ()) + " " + why);
      std::vector <BYTE> one;
      const bool plain = x86::assemble (options (exe), "mul rcx", at, &one, nullptr, &why) && x86::assemble (options (exe), "mul rax,rcx", at, &b, nullptr, &why);
      check ("mul with and without the accumulator", plain && one == b);
      const bool short_ok = x86::assemble (options (exe), "top: dec ecx\njnz short top", at, &b, nullptr, &why);
      check ("jnz short", short_ok && hex_bytes (b.data (), b.size ()) == "ffc975fc", hex_bytes (b.data (), b.size ()) + " " + why);
      const bool dec_ok = x86::assemble (options (exe), "mov eax,0n100\nadd eax,-1", at, &b, nullptr, &why);
      check ("decimal and negative", dec_ok && hex_bytes (b.data (), b.size ()) == "b86400000083c0ff", hex_bytes (b.data (), b.size ()) + " " + why);
    }

    relocation (exe);

    // The decoder against the debugger engine over whole modules
    sweep (exe, function_starts (exe, 6000), 400, "this exe");
    for (auto name : { L"\\ntdll.dll", L"\\ucrtbase.dll", L"\\d3d11.dll" })
    {
      const Image m = file_image (wstring (sys) + name);
      sweep (m, function_starts (m, 4000), 400, utf8 (name + 1).c_str ());
    }
    for (auto name : { L"\\ntdll.dll", L"\\kernel32.dll", L"\\ucrtbase.dll" })
    {
      const Image m = file_image (wstring (wow) + name);
      sweep (m, exports_of (m, 3000), 300, (utf8 (name + 1) + " (32-bit)").c_str ());
    }
  }
  catch (const Error& e) { printf ("FAIL  %s\n", e.text.c_str ()); ++g_failures; }

  printf ("%d checks, %d failed\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
