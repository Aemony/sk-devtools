// Looks up symbols in a Special K DLL's PDB (next to the DLL).
//
//   skcon-sym.exe <path to SpecialK64.dll or SpecialK32.dll> <name or * pattern>...
//
// Prints the DLL's identity, then one line per match:
//   <rva> size=<n> tag=<5 function, 7 data> bytes=<first 8 bytes in the file> <name>
// A function that was inlined or removed by the optimizer has no line.

#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <string.h>

#pragma comment (lib, "dbghelp.lib")

static const BYTE* g_image;
static DWORD       g_image_size;
static DWORD64     g_base;

static BOOL CALLBACK on_symbol (PSYMBOL_INFO sym, ULONG, PVOID)
{
  // Functions and data only, the PDB also has a public symbol for many of them
  if (sym->Tag != 5 && sym->Tag != 7) return TRUE;

  const DWORD rva = (DWORD)(sym->Address - g_base);
  printf ("%08lx size=%lu tag=%lu bytes=", rva, sym->Size, sym->Tag);
  for (DWORD i = 0; i < 8; ++i)
    printf ("%02x", rva + i < g_image_size ? g_image [rva + i] : 0);
  printf (" %s\n", sym->Name);
  return TRUE;
}

int main (int argc, char** argv)
{
  if (argc < 3)
  {
    printf ("Usage: %s <Special K DLL> <name or * pattern>...\n", argv [0]);
    return 1;
  }

  // Mapped as an image without running it; also works for the other bitness
  HMODULE image = LoadLibraryExA (argv [1], nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
  if (! image)
  {
    printf ("Cannot open %s (error %lu).\n", argv [1], GetLastError ());
    return 1;
  }

  g_image = (const BYTE*)((ULONG_PTR)image & ~(ULONG_PTR)3);

  const IMAGE_NT_HEADERS* nt = ImageNtHeader ((PVOID)g_image);
  if (! nt) { printf ("Not a valid DLL.\n"); return 1; }

  // Same offset in the 32- and 64-bit headers
  g_image_size = nt->OptionalHeader.SizeOfImage;

  char dir [MAX_PATH] = { };
  GetFullPathNameA (argv [1], MAX_PATH, dir, nullptr);
  if (char* slash = strrchr (dir, '\\')) *slash = '\0';

  HANDLE session = (HANDLE)1;
  SymSetOptions (SYMOPT_EXACT_SYMBOLS | SYMOPT_UNDNAME);

  if (! SymInitialize (session, dir, FALSE) ||
      ! (g_base = SymLoadModuleEx (session, nullptr, argv [1], nullptr, 0x10000000, 0, nullptr, 0)))
  {
    printf ("Cannot load symbols (error %lu).\n", GetLastError ());
    return 1;
  }

  IMAGEHLP_MODULE64 info = { sizeof (info) };
  SymGetModuleInfo64 (session, g_base, &info);

  const bool matched = info.SymType == SymPdb && ! info.PdbUnmatched;

  printf ("machine=%04x timestamp=%08lx imagesize=%08lx pdb=%s\n", nt->FileHeader.Machine,
            nt->FileHeader.TimeDateStamp, g_image_size, matched ? "ok" : "MISSING OR DIFFERENT BUILD");

  if (! matched) return 2;

  for (int i = 2; i < argc; ++i)
    SymEnumSymbols (session, g_base, argv [i], on_symbol, nullptr);

  return 0;
}
