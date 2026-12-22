#include "pac_patch.h"

#include <algorithm>
#include <cstring>

namespace ilayer::loader {

namespace {
constexpr uint32_t kNop = 0xD503201F;
constexpr uint32_t kRet = 0xD65F03C0;
}  // namespace

int rewriteOnePacInstruction(uint32_t w, uint32_t* out) {
    // --- HINT-space PAuth forms: PACIASP, AUTIASP, PACIA1716, XPACLRI, ... -----------
    // They are NOPs on CPUs without PAC but REAL on CPUs with it (Pixel 8+, many servers).
    // Since RETAB & co. are rewritten to plain RET, they must go too, or a signed LR would
    // reach RET. hint #n: 7 XPACLRI, 8/10/12/14 PACIA1716/PACIB1716/AUTIA1716/AUTIB1716,
    // 24..31 PACIAZ PACIASP... AUTIBSP.
    if ((w & 0xFFFFF01Fu) == 0xD503201Fu) {
        const uint32_t n = (w >> 5) & 0x7Fu;
        if (n == 7 || n == 8 || n == 10 || n == 12 || n == 14 || (n >= 24 && n <= 31)) {
            *out = kNop;
            return 1;
        }
        return 0;
    }
    // --- Data-processing (1 source): PACIA..AUTDB, PACIZA..AUTDZB, XPACI, XPACD -----
    // sf=1 S=0 | opcode2=00001 | opcode (6 bits) | Rn | Rd
    if ((w & 0xFFFFE000u) == 0xDAC10000u) {  // opcode 000000..000111 : PACI/D A/B, AUTI/D A/B (Rn = modifier)
        *out = kNop;
        return 1;
    }
    if ((w & 0xFFFFE000u) == 0xDAC12000u) {  // opcode 001000..001111 : Z forms (Rn must be 31)
        if ((w & 0x3E0u) != 0x3E0u) return 0;
        *out = kNop;
        return 1;
    }
    if ((w & 0xFFFFFBE0u) == 0xDAC143E0u) {  // XPACI (010000) / XPACD (010001)
        *out = kNop;
        return 1;
    }
    // --- PACGA Xd, Xn, Xm|SP ------------------------------------------------------
    if ((w & 0xFFE0FC00u) == 0x9AC03000u) {
        *out = 0xD2800000u | (w & 0x1Fu);  // MOVZ Xd, #0
        return 1;
    }
    // --- Unconditional branch (register): BRAA*, BLRAA*, RETAA/RETAB, ERETAA/ERETAB --
    if ((w & 0xFE000000u) == 0xD6000000u) {
        const uint32_t rn = (w >> 5) & 0x1Fu;
        const uint32_t rm = w & 0x1Fu;
        const uint32_t hi = w & 0xFFFFFC00u;  // opc, op2, op3 (everything but Rn and op4)
        switch (hi) {
            case 0xD61F0800u:  // BRAAZ (op4 must be 31)
            case 0xD61F0C00u:  // BRABZ
                if (rm != 31) return 0;
                *out = 0xD61F0000u | (rn << 5);
                return 1;
            case 0xD71F0800u:  // BRAA  Xn, Xm|SP
            case 0xD71F0C00u:  // BRAB
                *out = 0xD61F0000u | (rn << 5);
                return 1;
            case 0xD63F0800u:  // BLRAAZ (op4 must be 31)
            case 0xD63F0C00u:  // BLRABZ
                if (rm != 31) return 0;
                *out = 0xD63F0000u | (rn << 5);
                return 1;
            case 0xD73F0800u:  // BLRAA
            case 0xD73F0C00u:  // BLRAB
                *out = 0xD63F0000u | (rn << 5);
                return 1;
            case 0xD65F0800u:  // RETAA (Rn = 31, op4 = 31)
            case 0xD65F0C00u:  // RETAB
                if (rn == 31 && rm == 31) {
                    *out = kRet;
                    return 1;
                }
                return 0;
            case 0xD69F0800u:  // ERETAA / ERETAB: EL1 only, not available to user code
            case 0xD69F0C00u:
                return 0;
            default:
                return 0;
        }
    }
    // --- LDRAA / LDRAB Xt, [Xn, #simm]{!} ------------------------------------------
    // 11 111 0 00 | M S 1 | imm9 | W 1 | Rn | Rt
    if ((w & 0xFF200400u) == 0xF8200400u) {
        const uint32_t rt = w & 0x1Fu, rn = (w >> 5) & 0x1Fu;
        const uint32_t s = (w >> 22) & 1u, imm9 = (w >> 12) & 0x1FFu, wb = (w >> 11) & 1u;
        int32_t simm = static_cast<int32_t>((s << 9) | imm9);
        if (simm & 0x200) simm -= 0x400;  // 10-bit signed
        const int32_t offset = simm * 8;
        if (wb) {
            if (offset < -256 || offset > 255) return -1;
            *out = 0xF8400C00u | ((static_cast<uint32_t>(offset) & 0x1FFu) << 12) | (rn << 5) | rt;  // LDR Xt, [Xn, #off]!
            return 1;
        }
        if (offset >= 0) {
            *out = 0xF9400000u | (static_cast<uint32_t>(offset / 8) << 10) | (rn << 5) | rt;  // LDR Xt, [Xn, #off] (imm12 * 8)
            return 1;
        }
        if (offset >= -256) {
            *out = 0xF8400000u | ((static_cast<uint32_t>(offset) & 0x1FFu) << 12) | (rn << 5) | rt;  // LDUR
            return 1;
        }
        return -1;
    }
    return 0;
}

PacPatchStats patchPacInstructions(uint8_t* code, size_t size, const std::vector<SkipRange>& skipIn) {
    PacPatchStats st;
    std::vector<SkipRange> skip = skipIn;
    std::sort(skip.begin(), skip.end(), [](const SkipRange& a, const SkipRange& b) { return a.offset < b.offset; });
    size_t si = 0;
    for (size_t off = 0; off + 4 <= size; off += 4) {
        while (si < skip.size() && skip[si].offset + skip[si].length <= off) ++si;
        if (si < skip.size() && skip[si].offset < off + 4) continue;  // overlaps data
        uint32_t w;
        std::memcpy(&w, code + off, 4);
        uint32_t out = 0;
        const int r = rewriteOnePacInstruction(w, &out);
        if (r == 1) {
            std::memcpy(code + off, &out, 4);
            ++st.patched;
        } else if (r < 0) {
            if (st.unpatchable++ == 0) st.firstUnpatchable = off;
        }
    }
    return st;
}

}  // namespace ilayer::loader
