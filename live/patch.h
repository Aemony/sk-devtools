// The format of a patch. Keep in step with src/diagnostics/live_patch.cpp in Special K.
//
// A patch exports one symbol, SKLivePatch, which is a Header. Every address is relative to a DLL's base: for Fixup::target,
// Slot::target and Redirect::from that of the module next to it, which is 0 for Special K or the sequence number of an
// earlier patch, and the patch's own for the rest.
#pragma once

#include <windows.h>
#include <stdint.h>

namespace patch
{
  struct Table { uint32_t rva, count; };

  struct Header
  {
    static constexpr uint32_t Magic   = 0x504C4B53; // "SKLP"
    static constexpr uint32_t Version = 1;

    uint32_t magic, version;
    uint32_t sk_timestamp, sk_image_size;  // The build it was made for
    GUID     sk_pdb_guid;
    uint32_t sequence;
    uint32_t title;                        // What was saved
    Table    units, fixups, slots;
    Table    inits;                        // uint32_t, initializers of new variables
  };

  // One source file. A header can change many, which are switched together but can be undone one by one.
  struct Unit
  {
    uint32_t source;                       // Its name
    Table    redirects;
    uint32_t added;                        // How many new functions
  };

  // A place in the patch that refers to something that was there before it
  struct Fixup
  {
    uint32_t site;
    uint16_t type;                         // IMAGE_REL_AMD64_... or IMAGE_REL_I386_...
    uint16_t module;
    uint32_t target;
    int32_t  addend;
  };

  // A pointer that the patch jumps through to reach an earlier function
  struct Slot { uint32_t slot, target, module; };

  // from: the function that is replaced, to: the one in the patch
  struct Redirect { uint32_t from, module, to, name; };

  static_assert (sizeof (Header) == 72 && sizeof (Unit) == 16 && sizeof (Fixup) == 16 && sizeof (Slot) == 12 && sizeof (Redirect) == 16);
}
