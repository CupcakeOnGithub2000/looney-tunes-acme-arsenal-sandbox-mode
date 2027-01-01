// General-purpose mid-asm hooks. Game-specific features live in runtime/mods/.
//
// Each [[midasm_hook]] in config/575207D2.toml needs a function here (or in a
// mod) with the same name, taking the listed registers as PPCRegister&, and
// returning bool if the entry uses return_on_true/false or
// jump_address_on_true/false.
#include "runtime/guest.h"

using namespace acme;

// Reverse-engineering aid: drop this at any address to log the argument
// registers each time execution passes. Give each address its own TOML entry;
// several entries can share this name.
//
//   [[midasm_hook]]
//   name      = "TraceArgsHook"
//   address   = 0x82XXXXXX
//   registers = ["r3", "r4", "r5", "r6"]
void TraceArgsHook(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6)
{
    Log("trace: r3=%08X r4=%08X r5=%08X r6=%08X  (r3 as string: \"%.40s\")",
        r3.u32, r4.u32, r5.u32, r6.u32,
        (r3.u32 >= 0x10000 && r3.u32 < 0xC0000000) ? ReadCString(r3.u32, 40).c_str() : "");
}
