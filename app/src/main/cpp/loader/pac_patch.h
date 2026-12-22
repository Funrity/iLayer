// arm64e (pointer authentication) support for CPUs without PAC.
//
// arm64e binaries contain ARMv8.3 PAuth instructions. The "hint" forms (PACIASP,
// AUTIASP, XPACLRI, ...) run as NOPs on older CPUs, but the register forms (RETAB,
// BLRAAZ, LDRAA, PACIA x, AUTIA x, XPACI, ...) are undefined there. Every one of them
// is a single 4-byte instruction, so the loader rewrites them in place into plain
// equivalents. No pointer is ever signed, so every authentication "succeeds":
//   RETAA/RETAB            -> RET
//   BRAA*/BLRAA*           -> BR / BLR
//   LDRAA/LDRAB            -> LDR / LDUR (same address, no authentication)
//   PAC*/AUT*/XPAC* Xd     -> NOP (Xd keeps its unsigned value)
//   PACGA Xd,Xn,Xm         -> MOV Xd, #0
// This works because code and data are patched/loaded consistently: the loader also
// strips the authentication fields of fixups (see loader.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ilayer::loader {

struct PacPatchStats {
    size_t patched = 0;       // instructions rewritten
    size_t unpatchable = 0;   // PAuth instructions with no in-place equivalent (offset out of range)
    size_t firstUnpatchable = 0;  // byte offset (within the scanned region) of the first one
};

struct SkipRange {  // bytes inside a code region that are data (LC_DATA_IN_CODE)
    size_t offset = 0;
    size_t length = 0;
};

// Hint-space forms (PACIASP, AUTIASP, XPACLRI, ...) become NOPs as well: on CPUs that do have
// PAC they would otherwise sign LR while the rewritten RET no longer authenticates it.

// Rewrites the PAuth instructions found in `code[0..size)` (size must be a multiple
// of 4). Offsets in `skip` are relative to the start of `code`.
PacPatchStats patchPacInstructions(uint8_t* code, size_t size, const std::vector<SkipRange>& skip = {});

// Result of rewriting one instruction word, exposed for tests. Returns:
//   0 = not a PAuth register-form instruction (left alone),
//   1 = rewritten into *out,
//  -1 = is a PAuth instruction that cannot be rewritten in place.
int rewriteOnePacInstruction(uint32_t word, uint32_t* out);

}  // namespace ilayer::loader
