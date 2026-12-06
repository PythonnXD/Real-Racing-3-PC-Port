#include "rr3_patches.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace {

struct AddrRange {
    uint64_t lo = 0;
    uint64_t hi = 0;
};

constexpr uint32_t kPtLoad = 1u;
constexpr uint32_t kPfExec = 1u;

std::vector<AddrRange> GetLoadRanges(const LoadedModule& mod, bool exec_only) {
    std::vector<AddrRange> out;
    for (const auto& ph : mod.phdrs) {
        if (ph.p_type != kPtLoad || ph.p_filesz == 0) continue;
        if (exec_only && (ph.p_flags & kPfExec) == 0) continue;
        const uint64_t lo = mod.load_bias + ph.p_vaddr;
        const uint64_t hi = lo + ph.p_filesz;
        if (hi > lo) out.push_back({lo, hi});
    }
    return out;
}

bool IsReadable(const std::vector<AddrRange>& ranges, uint64_t va, uint64_t size) {
    if (va == 0 || va + size < va) return false;
    for (const auto& r : ranges) {
        if (va >= r.lo && va + size <= r.hi) return true;
    }
    return false;
}

bool ReadU16(const std::vector<AddrRange>& ranges, uint64_t va, uint16_t& out) {
    if (!IsReadable(ranges, va, 2)) return false;
    std::memcpy(&out, reinterpret_cast<const void*>(va), 2);
    return true;
}

bool ReadU32(const std::vector<AddrRange>& ranges, uint64_t va, uint32_t& out) {
    if (!IsReadable(ranges, va, 4)) return false;
    std::memcpy(&out, reinterpret_cast<const void*>(va), 4);
    return true;
}

bool ReadU64(const std::vector<AddrRange>& ranges, uint64_t va, uint64_t& out) {
    if (!IsReadable(ranges, va, 8)) return false;
    std::memcpy(&out, reinterpret_cast<const void*>(va), 8);
    return true;
}

uint64_t FindStringVa(const std::vector<AddrRange>& ranges, const char* needle, size_t len) {
    for (const auto& r : ranges) {
        const auto* begin = reinterpret_cast<const uint8_t*>(r.lo);
        const auto* end = reinterpret_cast<const uint8_t*>(r.hi);
        const auto* found = std::search(begin, end,
                                        reinterpret_cast<const uint8_t*>(needle),
                                        reinterpret_cast<const uint8_t*>(needle) + len);
        if (found != end) {
            return reinterpret_cast<uint64_t>(found);
        }
    }
    return 0;
}

uint64_t FindExportAddr(const LoadedModule& mod, const char* name) {
    auto it = mod.exports.find(name);
    return (it != mod.exports.end()) ? it->second : 0;
}

// Maps GOT slot VAs to symbol names and static targets (works before or after ApplyRelocations).
struct RelocIndex {
    std::unordered_map<uint64_t, std::string> plt_got_to_name;
    std::unordered_map<uint64_t, uint64_t> dyn_got_to_va;
};

RelocIndex BuildRelocIndex(const LoadedModule& mod) {
    RelocIndex idx;
    for (const auto& r : mod.rela_plt) {
        if (r.sym_idx < mod.dynsyms.size()) {
            const uint64_t got_va = mod.load_bias + r.offset;
            idx.plt_got_to_name[got_va] = mod.dynsyms[r.sym_idx].name;
        }
    }
    for (const auto& r : mod.rela_dyn) {
        const uint64_t got_va = mod.load_bias + r.offset;
        if (!mod.is_elf32) {
            if (r.type == 1027u) { // R_AARCH64_RELATIVE
                idx.dyn_got_to_va[got_va] = mod.load_bias + static_cast<uint64_t>(r.addend);
            } else if ((r.type == 257u || r.type == 1025u) && r.sym_idx < mod.dynsyms.size()) {
                // R_AARCH64_ABS64 / R_AARCH64_GLOB_DAT
                const auto& sym = mod.dynsyms[r.sym_idx];
                if (sym.value != 0) {
                    idx.dyn_got_to_va[got_va] = mod.load_bias + sym.value + static_cast<uint64_t>(r.addend);
                }
            }
        } else {
            if (r.type == 23u) { // R_ARM_RELATIVE
                if (got_va >= mod.load_bias && got_va + 4 <= mod.load_bias + mod.map_size) {
                    uint32_t val = 0;
                    std::memcpy(&val, reinterpret_cast<const void*>(got_va), 4);
                    idx.dyn_got_to_va[got_va] =
                        (val >= mod.load_bias && val < mod.load_bias + mod.map_size)
                            ? static_cast<uint64_t>(val)
                            : (mod.load_bias + val);
                }
            } else if ((r.type == 2u || r.type == 21u) && r.sym_idx < mod.dynsyms.size()) {
                const auto& sym = mod.dynsyms[r.sym_idx];
                if (sym.value != 0) {
                    idx.dyn_got_to_va[got_va] = mod.load_bias + sym.value;
                }
            }
        }
    }
    return idx;
}

// ARM64 decoders

bool DecodeA64Adrp(uint64_t pc, uint32_t w, uint32_t& rd, uint64_t& page) {
    if ((w & 0x9F000000u) != 0x90000000u) return false;
    rd = w & 0x1Fu;
    int64_t imm = static_cast<int64_t>((((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u));
    if (imm & (1LL << 20)) imm -= (1LL << 21);
    page = (pc & ~0xFFFULL) + static_cast<uint64_t>(imm << 12);
    return true;
}

bool DecodeA64Branch(uint64_t pc, uint32_t w, bool& is_link, uint64_t& target) {
    const uint32_t op = w & 0xFC000000u;
    if (op != 0x14000000u && op != 0x94000000u) return false;
    is_link = (op == 0x94000000u);
    int64_t imm = static_cast<int64_t>(w & 0x03FFFFFFu);
    if (imm & (1LL << 25)) imm -= (1LL << 26);
    target = pc + static_cast<uint64_t>(imm << 2);
    return true;
}

bool DecodeA64CondBranch(uint64_t pc, uint32_t w, uint32_t& cond, uint64_t& target) {
    if ((w & 0xFF000010u) != 0x54000000u) return false;
    cond = w & 0xFu;
    int64_t imm = static_cast<int64_t>((w >> 5) & 0x7FFFFu);
    if (imm & (1LL << 18)) imm -= (1LL << 19);
    target = pc + static_cast<uint64_t>(imm << 2);
    return true;
}

bool DecodeA64Cbnz(uint64_t pc, uint32_t w, bool& is_64, uint32_t& rt, uint64_t& target) {
    if ((w & 0x7F000000u) != 0x35000000u) return false;
    is_64 = (w & 0x80000000u) != 0;
    rt = w & 0x1Fu;
    int64_t imm = static_cast<int64_t>((w >> 5) & 0x7FFFFu);
    if (imm & (1LL << 18)) imm -= (1LL << 19);
    target = pc + static_cast<uint64_t>(imm << 2);
    return true;
}

bool DecodeA64LdrUimm64(uint32_t w, uint32_t& rt, uint32_t& rn, uint32_t& byte_off) {
    if ((w & 0xFFC00000u) != 0xF9400000u) return false;
    rt = w & 0x1Fu;
    rn = (w >> 5) & 0x1Fu;
    byte_off = ((w >> 10) & 0xFFFu) * 8u;
    return true;
}

bool ResolveA64Plt(const LoadedModule& mod,
                   const std::vector<AddrRange>& exec_ranges,
                   const std::vector<AddrRange>& all_ranges,
                   const RelocIndex& ridx,
                   uint64_t va,
                   std::string& out_sym,
                   uint64_t& out_target) {
    uint32_t w0 = 0, w1 = 0, w3 = 0;
    if (!ReadU32(exec_ranges, va, w0) || !ReadU32(exec_ranges, va + 4, w1) ||
        !ReadU32(exec_ranges, va + 12, w3)) {
        return false;
    }
    uint32_t rd = 0;
    uint64_t page = 0;
    if (!DecodeA64Adrp(va, w0, rd, page) || rd != 16u) return false;
    uint32_t rt = 0, rn = 0, off = 0;
    if (!DecodeA64LdrUimm64(w1, rt, rn, off) || rt != 17u || rn != 16u) return false;
    if (w3 != 0xD61F0220u) return false; // br x17
    const uint64_t got_va = page + off;

    auto it = ridx.plt_got_to_name.find(got_va);
    if (it != ridx.plt_got_to_name.end()) {
        out_sym = it->second;
        auto ex = mod.exports.find(out_sym);
        if (ex != mod.exports.end()) {
            out_target = ex->second;
            return true;
        }
    }
    // Fall back to the relocated GOT entry if already populated.
    uint64_t live = 0;
    if (ReadU64(all_ranges, got_va, live) && IsReadable(exec_ranges, live, 4)) {
        out_target = live;
        return true;
    }
    return !out_sym.empty();
}

uint64_t FollowA64TailBranch(const std::vector<AddrRange>& exec_ranges, uint64_t fn_va) {
    if (!fn_va) return 0;
    for (uint64_t off = 0; off < 0x30; off += 4) {
        uint32_t w = 0;
        if (!ReadU32(exec_ranges, fn_va + off, w)) break;
        bool is_link = false;
        uint64_t target = 0;
        if (DecodeA64Branch(fn_va + off, w, is_link, target) && !is_link &&
            IsReadable(exec_ranges, target, 16)) {
            return target;
        }
        if (w == 0xD65F03C0u) break; // ret
    }
    return fn_va;
}

std::vector<uint64_t> FindA64StringXrefs(const std::vector<AddrRange>& exec_ranges,
                                         uint64_t str_va,
                                         size_t max_hits = 8) {
    std::vector<uint64_t> hits;
    if (!str_va) return hits;
    const uint64_t str_page = str_va & ~0xFFFULL;
    const uint32_t str_lo = static_cast<uint32_t>(str_va & 0xFFFULL);

    for (const auto& r : exec_ranges) {
        for (uint64_t pc = r.lo; pc + 8 <= r.hi; pc += 4) {
            uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
            uint32_t rd = 0;
            uint64_t page = 0;
            if (!DecodeA64Adrp(pc, w, rd, page) || page != str_page) continue;
            for (int k = 1; k <= 6 && pc + static_cast<uint64_t>(k * 4) + 4 <= r.hi; ++k) {
                uint32_t w2 = *reinterpret_cast<const uint32_t*>(pc + static_cast<uint64_t>(k * 4));
                // ADD Xd/Wd, Xn/Wn, #imm12 (sh=0)
                if ((w2 & 0x7FC00000u) == 0x11000000u &&
                    ((w2 >> 5) & 0x1Fu) == rd &&
                    ((w2 >> 10) & 0xFFFu) == str_lo) {
                    hits.push_back(pc);
                    if (hits.size() >= max_hits) return hits;
                    break;
                }
            }
        }
    }
    return hits;
}

// Trace backwards in [lo, hi) for ADRP + LDR defining reg.
uint64_t TraceA64GotLoad(const std::vector<AddrRange>& exec_ranges,
                         uint64_t lo, uint64_t hi, uint32_t reg) {
    if (hi <= lo) return 0;
    for (uint64_t pc = hi - 4; pc >= lo; pc -= 4) {
        uint32_t w = 0;
        if (!ReadU32(exec_ranges, pc, w)) break;
        uint32_t rt = 0, rn = 0, off = 0;
        if (DecodeA64LdrUimm64(w, rt, rn, off) && rt == reg) {
            // Look back up to 6 instructions for ADRP xRn, page.
            const uint64_t adrp_lo = (pc > lo + 24) ? (pc - 24) : lo;
            for (uint64_t p2 = pc - 4; p2 >= adrp_lo; p2 -= 4) {
                uint32_t w2 = 0;
                if (!ReadU32(exec_ranges, p2, w2)) break;
                uint32_t rd = 0;
                uint64_t page = 0;
                if (DecodeA64Adrp(p2, w2, rd, page) && rd == rn) {
                    return page + off;
                }
                if (p2 == adrp_lo) break;
            }
        }
        if (pc == lo) break;
    }
    return 0;
}

uint64_t FindA64FuncPrologue(const std::vector<AddrRange>& exec_ranges,
                             uint64_t inside_va,
                             uint64_t max_back = 0x400) {
    uint64_t best = 0;
    const uint64_t scan_lo = (inside_va > max_back) ? (inside_va - max_back) : 0;
    for (uint64_t pc = inside_va; pc >= scan_lo; pc -= 4) {
        uint32_t w = 0;
        if (!ReadU32(exec_ranges, pc, w)) break;
        if (w == 0xD65F03C0u || (w & 0xFFE0001Fu) == 0xD4200000u) { // ret / brk
            break;
        }
        // sub sp, sp, #imm  or  pre-indexed stp/str to sp
        const bool is_sub_sp = (w & 0xFFC003FFu) == 0xD10003FFu;
        const bool is_stp_pre = (w & 0x7FC003E0u) == 0x298003E0u;
        const bool is_str_pre = (w & 0xFFE00FE0u) == 0xF8000FE0u;
        if (is_sub_sp || is_stp_pre || is_str_pre) {
            best = pc;
        }
        if (pc == scan_lo) break;
    }
    return best;
}

void DiscoverArm64(const LoadedModule& mod,
                   const std::vector<AddrRange>& exec_ranges,
                   const std::vector<AddrRange>& all_ranges,
                   const RelocIndex& ridx,
                   Rr3PatchSites& out) {
    // Menu FPS unlock: usleep inside OnViewRender.
    const uint64_t vr_jni = FindExportAddr(mod, "Java_com_firemint_realracing_MainActivity_onViewRenderJNI");
    const uint64_t on_view_render = FollowA64TailBranch(exec_ranges, vr_jni);
    if (on_view_render) {
        for (uint64_t off = 0; off < 0x1400; off += 4) {
            const uint64_t pc = on_view_render + off;
            uint32_t w = 0;
            if (!ReadU32(exec_ranges, pc, w)) break;
            bool is_link = false;
            uint64_t tgt = 0;
            if (!DecodeA64Branch(pc, w, is_link, tgt) || !is_link) continue;
            std::string sym;
            uint64_t resolved = 0;
            if (!ResolveA64Plt(mod, exec_ranges, all_ranges, ridx, tgt, sym, resolved) || sym != "usleep") {
                continue;
            }
            // Make sure this is the frame-throttle sleep (multiplies by 1000 / 0x3e8).
            bool has_1000_or_mul = false;
            for (uint64_t back = 4; back <= 32 && pc >= on_view_render + back; back += 4) {
                uint32_t wb = 0;
                if (!ReadU32(exec_ranges, pc - back, wb)) break;
                if ((wb & 0xFFFFFFE0u) == 0x52807D00u || // mov wR, #0x3e8
                    (wb & 0x7FE0FC00u) == 0x1B007C00u) { // mul wD/xD, wN, wM
                    has_1000_or_mul = true;
                    break;
                }
            }
            if (has_1000_or_mul) {
                out.menu_usleep_lo = pc - 0x20ULL;
                out.menu_usleep_hi = pc + 0x20ULL;
                break;
            }
        }
    }

    // OnViewChanged: resize skip, DeviceSettings, gScreen, gR, gRes, and mtScreen helpers.
    const uint64_t vc_jni = FindExportAddr(mod, "Java_com_firemint_realracing_MainActivity_onViewChangedJNI");
    const uint64_t on_view_changed = FollowA64TailBranch(exec_ranges, vc_jni);
    uint64_t skip_target = 0;
    if (on_view_changed) {
        for (uint64_t off = 0; off < 0xB00; off += 4) {
            const uint64_t pc = on_view_changed + off;
            uint32_t w = 0;
            if (!ReadU32(exec_ranges, pc, w)) break;
            bool is_64 = false;
            uint32_t rt = 0;
            uint64_t tgt = 0;
            if (!DecodeA64Cbnz(pc, w, is_64, rt, tgt) || !is_64) continue;
            if (tgt <= pc || tgt > pc + 0x600ULL) continue;

            // Expect ldr xR, [xR, #8] within the previous 4 instructions.
            bool has_prev_ldr8 = false;
            for (uint64_t back = 4; back <= 16 && pc >= on_view_changed + back; back += 4) {
                uint32_t wb = 0;
                if (!ReadU32(exec_ranges, pc - back, wb)) break;
                uint32_t lrt = 0, lrn = 0, loff = 0;
                if (DecodeA64LdrUimm64(wb, lrt, lrn, loff) && lrt == rt && lrn == rt && loff == 8u) {
                    has_prev_ldr8 = true;
                    break;
                }
            }
            if (!has_prev_ldr8) continue;

            // Expect vtable call [+8] (ldr xT, [xT, #8]; blr xT) within the next 6 instructions.
            bool has_next_vcall8 = false;
            for (uint64_t fwd = 4; fwd <= 24; fwd += 4) {
                uint32_t wf0 = 0, wf1 = 0;
                if (!ReadU32(exec_ranges, pc + fwd, wf0) || !ReadU32(exec_ranges, pc + fwd + 4, wf1)) break;
                uint32_t vrt = 0, vrn = 0, voff = 0;
                if (DecodeA64LdrUimm64(wf0, vrt, vrn, voff) && vrt == vrn && voff == 8u &&
                    (wf1 & 0xFFFFFC1Fu) == 0xD63F0000u && ((wf1 >> 5) & 0x1Fu) == vrt) {
                    has_next_vcall8 = true;
                    break;
                }
            }
            if (!has_next_vcall8) continue;

            out.resize_skip_insn = pc;
            skip_target = tgt;
            break;
        }
    }

    if (out.resize_skip_insn && skip_target) {
        // DeviceSettings pointer and 3D_SCENE_SCALE offset right before resize_skip.
        const uint64_t dev_scan_lo =
            (out.resize_skip_insn > on_view_changed + 0xC0ULL) ? (out.resize_skip_insn - 0xC0ULL) : on_view_changed;
        for (uint64_t pc = dev_scan_lo; pc < out.resize_skip_insn; pc += 4) {
            uint32_t w = 0;
            if (!ReadU32(exec_ranges, pc, w)) break;
            if ((w & 0xFFFFFFE0u) != 0x1E2E1000u) continue; // fmov sK, #1.0
            const uint32_t s_one = w & 0x1Fu;
            for (uint64_t fwd = 4; fwd <= 24 && pc + fwd < out.resize_skip_insn; fwd += 4) {
                uint32_t wl = 0, wc = 0;
                if (!ReadU32(exec_ranges, pc + fwd, wl) || !ReadU32(exec_ranges, pc + fwd + 4, wc)) break;
                // ldr sA, [xB, #imm*4] followed by fcmp sA, s_one
                if ((wl & 0xFFC00000u) != 0xBD400000u) continue;
                const uint32_t s_val = wl & 0x1Fu;
                const uint32_t base_reg = (wl >> 5) & 0x1Fu;
                const uint32_t scale_off = ((wl >> 10) & 0xFFFu) * 4u;
                if ((wc & 0xFFE0FC1Fu) != 0x1E202000u) continue;
                const uint32_t fn_reg = (wc >> 5) & 0x1Fu;
                const uint32_t fm_reg = (wc >> 16) & 0x1Fu;
                if (!((fn_reg == s_val && fm_reg == s_one) || (fn_reg == s_one && fm_reg == s_val))) continue;

                // Walk backwards from ldr s0 to trace the GOT load and any intermediate deref offset.
                std::vector<uint32_t> deref_offs;
                uint64_t got_va = 0;
                uint32_t cur_reg = base_reg;
                const uint64_t back_lo = (pc + fwd > on_view_changed + 40) ? (pc + fwd - 40) : on_view_changed;
                for (uint64_t bp = pc + fwd - 4; bp >= back_lo; bp -= 4) {
                    uint32_t wb = 0;
                    if (!ReadU32(exec_ranges, bp, wb)) break;
                    uint32_t lrt = 0, lrn = 0, loff = 0;
                    if (DecodeA64LdrUimm64(wb, lrt, lrn, loff) && lrt == cur_reg) {
                        // Paired ADRP means this LDR is the GOT load itself.
                        bool is_got = false;
                        const uint64_t alo = (bp > back_lo + 20) ? (bp - 20) : back_lo;
                        for (uint64_t ap = bp - 4; ap >= alo; ap -= 4) {
                            uint32_t wa = 0;
                            if (!ReadU32(exec_ranges, ap, wa)) break;
                            uint32_t ard = 0;
                            uint64_t page = 0;
                            if (DecodeA64Adrp(ap, wa, ard, page) && ard == lrn) {
                                got_va = page + loff;
                                is_got = true;
                                break;
                            }
                            // Stop if an intervening LDR overwrote lrn before ADRP.
                            uint32_t irt = 0, irn = 0, ioff = 0;
                            if (DecodeA64LdrUimm64(wa, irt, irn, ioff) && irt == lrn) {
                                break;
                            }
                            if (ap == alo) break;
                        }
                        if (is_got) break;
                        deref_offs.push_back(loff);
                        cur_reg = lrn;
                    }
                    if (bp == back_lo) break;
                }
                if (got_va && !deref_offs.empty() && deref_offs.size() <= 2 && scale_off > 0 && scale_off < 0x200u) {
                    out.dev_cfg_got = got_va;
                    // deref_offs[0] is the last deref before ldr s0, [xR, #scale_off].
                    // v14.0.1 uses 1 deref (*(*got)); v7.6.0 uses 2 (*(*(*got) + 0x78)).
                    out.dev_cfg_member_off = (deref_offs.size() == 2) ? deref_offs[0] : 0u;
                    out.dev_scene_scale_off = scale_off;
                }
                break;
            }
            if (out.dev_cfg_got) break;
        }

        // g_gfx_got (vcall +0x68) and g_screen_got (vcall +0x48) at skip_target.
        const uint64_t pre_lo =
            (out.resize_skip_insn > on_view_changed + 0x40ULL) ? (out.resize_skip_insn - 0x40ULL) : on_view_changed;
        for (uint64_t pc = skip_target; pc < skip_target + 0x50ULL; pc += 4) {
            uint32_t w0 = 0, w1 = 0;
            if (!ReadU32(exec_ranges, pc, w0) || !ReadU32(exec_ranges, pc + 4, w1)) break;
            uint32_t vrt = 0, vrn = 0, voff = 0;
            if (!DecodeA64LdrUimm64(w0, vrt, vrn, voff) || vrt != vrn) continue;
            if ((w1 & 0xFFFFFC1Fu) != 0xD63F0000u || ((w1 >> 5) & 0x1Fu) != vrt) continue;
            if (voff != 0x68u && voff != 0x48u) continue;

            // Find preceding ldr x0, [xObjReg] within 6 instructions.
            uint32_t obj_reg = 31u;
            uint64_t ldr_x0_pc = 0;
            const uint64_t llo = (pc > skip_target + 24) ? (pc - 24) : skip_target;
            for (uint64_t lp = pc - 4; lp >= llo; lp -= 4) {
                uint32_t wl = 0;
                if (!ReadU32(exec_ranges, lp, wl)) break;
                uint32_t lrt = 0, lrn = 0, loff = 0;
                if (DecodeA64LdrUimm64(wl, lrt, lrn, loff) && lrt == 0u && loff == 0u) {
                    obj_reg = lrn;
                    ldr_x0_pc = lp;
                    break;
                }
                if (lp == llo) break;
            }
            if (obj_reg >= 31u) continue;
            uint64_t got_va = TraceA64GotLoad(exec_ranges, skip_target, ldr_x0_pc, obj_reg);
            if (!got_va) {
                got_va = TraceA64GotLoad(exec_ranges, pre_lo, out.resize_skip_insn, obj_reg);
            }
            if (voff == 0x68u && !out.g_gfx_got) out.g_gfx_got = got_va;
            if (voff == 0x48u && !out.g_screen_got) out.g_screen_got = got_va;
        }

        // g_gui_layout_got, GuiLayout::SetDimensions, and mtScreen::setSafeArea in [resize_skip, skip_target).
        uint64_t safe_area_fn = 0;
        for (uint64_t pc = out.resize_skip_insn; pc < skip_target; pc += 4) {
            uint32_t w = 0;
            if (!ReadU32(exec_ranges, pc, w)) break;
            // csel w1, wN, wM, lt  ->  (w & 0xFFE0FC1Fu) == 0x1A80B001u
            if ((w & 0xFFE0FC1Fu) != 0x1A80B001u) continue;
            uint64_t csel2_pc = 0;
            for (uint64_t f = 4; f <= 16 && pc + f < skip_target; f += 4) {
                uint32_t wf = 0;
                if (!ReadU32(exec_ranges, pc + f, wf)) break;
                if ((wf & 0xFFE0FC1Fu) == 0x1A80B002u) { // csel w2, wN, wM, lt
                    csel2_pc = pc + f;
                    break;
                }
            }
            if (!csel2_pc) continue;
            // Expect bl GuiLayout::SetDimensions right after csel w2.
            uint32_t wbl = 0;
            bool is_link = false;
            uint64_t bl_tgt = 0;
            if (!ReadU32(exec_ranges, csel2_pc + 4, wbl) ||
                !DecodeA64Branch(csel2_pc + 4, wbl, is_link, bl_tgt) || !is_link) {
                continue;
            }
            std::string plt_sym;
            uint64_t plt_resolved = 0;
            if (ResolveA64Plt(mod, exec_ranges, all_ranges, ridx, bl_tgt, plt_sym, plt_resolved) && plt_resolved) {
                out.fn_gui_set_dims = plt_resolved;
            } else {
                out.fn_gui_set_dims = bl_tgt;
            }
            // Trace ldr x0, [xReg] around csel1..csel2 for g_gui_layout_got.
            for (uint64_t lp = pc - 4; lp <= csel2_pc; lp += 4) {
                uint32_t wl = 0;
                if (!ReadU32(exec_ranges, lp, wl)) break;
                uint32_t lrt = 0, lrn = 0, loff = 0;
                if (DecodeA64LdrUimm64(wl, lrt, lrn, loff) && lrt == 0u && loff == 0u) {
                    const uint64_t tlo = (pc > out.resize_skip_insn + 24) ? (pc - 24) : out.resize_skip_insn;
                    out.g_gui_layout_got = TraceA64GotLoad(exec_ranges, tlo, lp, lrn);
                    break;
                }
            }
            // Look back up to 24 bytes for bl mtScreen::setSafeArea.
            const uint64_t slo = (pc > out.resize_skip_insn + 24) ? (pc - 24) : out.resize_skip_insn;
            for (uint64_t sp = pc - 4; sp >= slo; sp -= 4) {
                uint32_t ws = 0;
                if (!ReadU32(exec_ranges, sp, ws)) break;
                bool sl = false;
                uint64_t st = 0;
                if (DecodeA64Branch(sp, ws, sl, st) && sl) {
                    std::string ssym;
                    uint64_t sres = 0;
                    if (ResolveA64Plt(mod, exec_ranges, all_ranges, ridx, st, ssym, sres) && sres) {
                        safe_area_fn = sres;
                    } else {
                        safe_area_fn = st;
                    }
                    break;
                }
                if (sp == slo) break;
            }
            break;
        }

        // mtScreen::setViewport and setWindowClip (exports first, then adjacent to setSafeArea).
        out.fn_screen_set_vp = FindExportAddr(mod, "_ZN8mtScreen11setViewportEiijj");
        out.fn_screen_set_clip = FindExportAddr(mod, "_ZN8mtScreen13setWindowClipEiijj");
        if ((!out.fn_screen_set_vp || !out.fn_screen_set_clip) && safe_area_fn) {
            for (uint64_t off = 0; off < 0x300; off += 4) {
                const uint64_t pc = safe_area_fn + off;
                uint32_t w0 = 0;
                if (!ReadU32(exec_ranges, pc, w0)) break;
                // ldr wR, [x0, #0x10]  ->  (w0 & 0xFFFFFFE0u) == 0xB9401000u
                if ((w0 & 0xFFFFFFE0u) != 0xB9401000u) continue;
                const uint32_t r_orient = w0 & 0x1Fu;
                // Expect cmp wR, #3 / #2 / #1 within the next 10 instructions.
                bool has_cmp3 = false, has_cmp2 = false, has_cmp1 = false;
                for (uint64_t f = 4; f <= 40; f += 4) {
                    uint32_t wf = 0;
                    if (!ReadU32(exec_ranges, pc + f, wf)) break;
                    const uint32_t cmp_base = 0x7100001Fu | (r_orient << 5);
                    if (wf == (cmp_base | (3u << 10))) has_cmp3 = true;
                    else if (wf == (cmp_base | (2u << 10))) has_cmp2 = true;
                    else if (wf == (cmp_base | (1u << 10))) has_cmp1 = true;
                }
                if (has_cmp3 && has_cmp2 && has_cmp1) {
                    if (!out.fn_screen_set_vp) {
                        out.fn_screen_set_vp = pc;
                        off += 0x40; // advance past body to find setWindowClip
                    } else if (!out.fn_screen_set_clip) {
                        out.fn_screen_set_clip = pc;
                        break;
                    }
                }
            }
        }
    }

    // Quality tier selection: callers of ApplyPlatformSettings / loadSettings.
    {
        std::unordered_set<uint64_t> apply_targets;
        uint64_t load_sym = FindExportAddr(mod, "_ZN10ndActivity12loadSettingsE14DevicePlatform");
        if (load_sym) apply_targets.insert(load_sym);

        static constexpr char kPlatStr[] = "======= platform %s";
        const uint64_t plat_str_va = FindStringVa(all_ranges, kPlatStr, sizeof(kPlatStr) - 1);
        for (uint64_t xref : FindA64StringXrefs(exec_ranges, plat_str_va, 4)) {
            uint64_t entry = FindA64FuncPrologue(exec_ranges, xref);
            if (entry) apply_targets.insert(entry);
        }
        // Also add any PLT stub targeting _ZN10ndActivity12loadSettingsE14DevicePlatform.
        if (!apply_targets.empty()) {
            for (const auto& r : exec_ranges) {
                for (uint64_t pc = r.lo; pc + 16 <= r.hi; pc += 4) {
                    uint32_t w0 = *reinterpret_cast<const uint32_t*>(pc);
                    if ((w0 & 0x9F00001Fu) != 0x90000010u) continue;
                    std::string psym;
                    uint64_t ptgt = 0;
                    if (ResolveA64Plt(mod, exec_ranges, all_ranges, ridx, pc, psym, ptgt)) {
                        if (psym == "_ZN10ndActivity12loadSettingsE14DevicePlatform" ||
                            (ptgt && apply_targets.count(ptgt))) {
                            apply_targets.insert(pc);
                        }
                    }
                }
            }
            for (const auto& r : exec_ranges) {
                for (uint64_t pc = r.lo; pc + 4 <= r.hi; pc += 4) {
                    uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
                    bool is_link = false;
                    uint64_t tgt = 0;
                    if (!DecodeA64Branch(pc, w, is_link, tgt)) continue;
                    if (!apply_targets.count(tgt)) continue;
                    // Look back 1..5 instructions for mov w1, w0 (0x2A0003E1).
                    for (uint64_t back = 4; back <= 20 && pc >= r.lo + back; back += 4) {
                        uint32_t wb = *reinterpret_cast<const uint32_t*>(pc - back);
                        if (wb == 0x2A0003E1u) {
                            out.quality_tier_insns.push_back(pc - back);
                            break;
                        }
                    }
                }
            }
        }
    }

    // GuiResourceManager::Init 2048x1536 guard branch.
    {
        static constexpr char kGuiAssets[] = "gui_assets";
        const uint64_t ga_va = FindStringVa(all_ranges, kGuiAssets, sizeof(kGuiAssets)); // includes NUL
        for (uint64_t xref : FindA64StringXrefs(exec_ranges, ga_va, 4)) {
            for (uint64_t off = 0x20; off < 0x400; off += 4) {
                const uint64_t pc = xref + off;
                uint32_t w0 = 0, w1 = 0;
                if (!ReadU32(exec_ranges, pc, w0) || !ReadU32(exec_ranges, pc + 4, w1)) break;
                if (w0 != 0x7100081Fu) continue; // cmp w0, #2
                uint32_t c1 = 0;
                uint64_t loop_tgt = 0;
                if (!DecodeA64CondBranch(pc + 4, w1, c1, loop_tgt) || c1 != 1u) continue; // b.ne
                bool saw_bls = false;
                for (uint64_t f = 8; f < 0x80; f += 4) {
                    uint32_t wf = 0;
                    if (!ReadU32(exec_ranges, pc + f, wf)) break;
                    uint32_t cf = 0;
                    uint64_t ftgt = 0;
                    if (!DecodeA64CondBranch(pc + f, wf, cf, ftgt)) continue;
                    if (cf == 9u) { // b.ls
                        saw_bls = true;
                    } else if (cf == 8u && saw_bls && ftgt == loop_tgt) { // b.hi -> same loop target
                        out.skip_2048_insn = pc + f;
                        break;
                    }
                }
                if (out.skip_2048_insn) break;
            }
            if (out.skip_2048_insn) break;
        }
    }

    // enable_optimized_logic byte flag (present on v14.x+ LTS builds).
    {
        static constexpr char kOptLogic[] = "enable_optimized_logic";
        const uint64_t opt_va = FindStringVa(all_ranges, kOptLogic, sizeof(kOptLogic));
        for (uint64_t xref : FindA64StringXrefs(exec_ranges, opt_va, 4)) {
            for (uint64_t off = 0; off < 0x80; off += 4) {
                const uint64_t pc = xref + off;
                uint32_t w0 = 0;
                if (!ReadU32(exec_ranges, pc, w0)) break;
                // and wA, w0, #1  ->  (w0 & 0xFFFFFFE0u) == 0x12000000u
                if ((w0 & 0xFFFFFFE0u) != 0x12000000u) continue;
                const uint32_t reg_val = w0 & 0x1Fu;
                for (uint64_t f = 4; f <= 12; f += 4) {
                    uint32_t ws = 0;
                    if (!ReadU32(exec_ranges, pc + f, ws)) break;
                    // strb wVal, [xPtr]  ->  (ws & 0xFFFFFC00u) == 0x39000000u
                    if ((ws & 0xFFFFFC00u) == 0x39000000u && (ws & 0x1Fu) == reg_val) {
                        const uint32_t ptr_reg = (ws >> 5) & 0x1Fu;
                        const uint64_t got_va = TraceA64GotLoad(exec_ranges, xref, pc + f, ptr_reg);
                        if (got_va) {
                            // Prefer the relocated GOT entry; fall back to static rela_dyn.
                            uint64_t target_flag = 0;
                            if (ReadU64(all_ranges, got_va, target_flag) &&
                                target_flag >= mod.load_bias &&
                                target_flag < mod.load_bias + mod.map_size) {
                                out.optimized_logic_flag = target_flag;
                            } else {
                                auto it = ridx.dyn_got_to_va.find(got_va);
                                if (it != ridx.dyn_got_to_va.end()) {
                                    out.optimized_logic_flag = it->second;
                                }
                            }
                        }
                        break;
                    }
                }
                if (out.optimized_logic_flag) break;
            }
            if (out.optimized_logic_flag) break;
        }
    }

    // DeviceSettings field offsets from DeviceSettings::Init string refs.
    {
        auto find_str_u32_store = [&](const char* key) -> uint32_t {
            const uint64_t sva = FindStringVa(all_ranges, key, std::strlen(key) + 1);
            for (uint64_t xref : FindA64StringXrefs(exec_ranges, sva, 2)) {
                for (uint64_t off = 0; off < 0x60; off += 4) {
                    uint32_t w = 0;
                    if (!ReadU32(exec_ranges, xref + off, w)) break;
                    // str w0, [x19..x28, #uimm*4]
                    if ((w & 0xFFC0001Fu) == 0xB9000000u) {
                        const uint32_t rn = (w >> 5) & 0x1Fu;
                        const uint32_t field = ((w >> 10) & 0xFFFu) * 4u;
                        if (rn >= 19u && rn <= 28u && field > 0 && field < 0x400u) return field;
                    }
                }
            }
            return 0;
        };
        auto find_str_f32_store = [&](const char* key) -> uint32_t {
            const uint64_t sva = FindStringVa(all_ranges, key, std::strlen(key) + 1);
            for (uint64_t xref : FindA64StringXrefs(exec_ranges, sva, 2)) {
                for (uint64_t off = 0; off < 0xB0; off += 4) {
                    uint32_t w = 0;
                    if (!ReadU32(exec_ranges, xref + off, w)) break;
                    // str s0, [x19..x28, #uimm*4]
                    if ((w & 0xFFC0001Fu) == 0xBD000000u) {
                        const uint32_t rn = (w >> 5) & 0x1Fu;
                        const uint32_t field = ((w >> 10) & 0xFFFu) * 4u;
                        if (rn >= 19u && rn <= 28u && field > 0 && field < 0x400u) return field;
                    }
                }
            }
            return 0;
        };
        auto find_lod_add = [&](const char* key) -> uint32_t {
            const uint64_t sva = FindStringVa(all_ranges, key, std::strlen(key) + 1);
            for (uint64_t xref : FindA64StringXrefs(exec_ranges, sva, 2)) {
                const uint64_t lo = (xref > 0x18) ? (xref - 0x18) : xref;
                for (uint64_t pc = lo; pc < xref + 0x44; pc += 4) {
                    uint32_t w = 0;
                    if (!ReadU32(exec_ranges, pc, w)) break;
                    // add xD, x19..x28, #imm12
                    if ((w & 0xFFC00000u) == 0x91000000u) {
                        const uint32_t rn = (w >> 5) & 0x1Fu;
                        const uint32_t imm = (w >> 10) & 0xFFFu;
                        if (rn >= 19u && rn <= 28u && imm >= 0x40u && imm < 0x400u) return imm;
                    }
                }
            }
            return 0;
        };
        auto find_bool_store = [&](const char* key) -> uint32_t {
            const uint64_t sva = FindStringVa(all_ranges, key, std::strlen(key) + 1);
            for (uint64_t xref : FindA64StringXrefs(exec_ranges, sva, 2)) {
                for (uint64_t off = 0; off < 0x60; off += 4) {
                    uint32_t w0 = 0, w1 = 0;
                    if (!ReadU32(exec_ranges, xref + off, w0) || !ReadU32(exec_ranges, xref + off + 4, w1)) break;
                    if ((w0 & 0xFFFFFFE0u) == 0x12000000u && (w1 & 0xFFC00000u) == 0x39000000u &&
                        (w1 & 0x1Fu) == (w0 & 0x1Fu)) {
                        const uint32_t rn = (w1 >> 5) & 0x1Fu;
                        const uint32_t field = (w1 >> 10) & 0xFFFu;
                        if (rn >= 19u && rn <= 28u && field > 0 && field < 0x400u) return field;
                    }
                }
            }
            return 0;
        };

        out.dev_pix_thresh_off = find_str_u32_store("PIXEL_THRESHOLD_NORMAL");
        out.dev_prop_cov_off = find_str_f32_store("PROP_MIN_COVERAGE");
        out.dev_opp_lod_off = find_lod_add("CAR_LOD_MAPPING_OPPONENT");
        out.dev_wheels_lod_off = find_lod_add("CAR_LOD_MAPPING_WHEELS");
        out.dev_driver_lod_off = find_lod_add("CAR_LOD_MAPPING_DRIVER");
        out.dev_mipmap_lod_off = find_lod_add("CAR_LOD_MAPPING_MIPMAP_OPPONENTS");
        out.dev_lemans_hack_off = find_bool_store("LOW_MEMORY_LEMANS_HACK");
    }

    // mtRenderGL FBO cache offset (GL_FRAMEBUFFER 0x8D40 + bl + cache writes).
    {
        for (const auto& r : exec_ranges) {
            for (uint64_t pc = r.lo; pc + 44 <= r.hi; pc += 4) {
                if (*reinterpret_cast<const uint32_t*>(pc) != 0x5291A800u) continue; // mov w0, #0x8d40
                bool saw_bl = false;
                for (uint64_t f = 4; f <= 40; f += 4) {
                    uint32_t wf = *reinterpret_cast<const uint32_t*>(pc + f);
                    bool is_link = false;
                    uint64_t tgt = 0;
                    if (!saw_bl) {
                        if (DecodeA64Branch(pc + f, wf, is_link, tgt) && is_link) saw_bl = true;
                        continue;
                    }
                    // v14.0.1 shape: str xR, [xB, #off]; str xR, [xB, #off+8]; str wzr, [xB, #off+16]
                    if ((wf & 0xFFC00000u) == 0xF9000000u && f + 8 <= 40) {
                        const uint32_t rt = wf & 0x1Fu;
                        const uint32_t rn = (wf >> 5) & 0x1Fu;
                        const uint32_t off = ((wf >> 10) & 0xFFFu) * 8u;
                        uint32_t wf2 = *reinterpret_cast<const uint32_t*>(pc + f + 4);
                        uint32_t wf3 = *reinterpret_cast<const uint32_t*>(pc + f + 8);
                        if (off >= 0x400u && off < 0x900u &&
                            (wf2 & 0xFFC00000u) == 0xF9000000u &&
                            (wf2 & 0x1Fu) == rt && ((wf2 >> 5) & 0x1Fu) == rn &&
                            ((wf2 >> 10) & 0xFFFu) * 8u == off + 8u &&
                            (wf3 & 0xFFC0001Fu) == 0xB900001Fu && ((wf3 >> 5) & 0x1Fu) == rn &&
                            ((wf3 >> 10) & 0xFFFu) * 4u == off + 16u) {
                            out.gfx_fbo_cache_off = off;
                            break;
                        }
                    }
                    // v7.6.0 shape: add xT, xB, #off; movi v0.2d, #0
                    if ((wf & 0xFFC00000u) == 0x91000000u && f + 4 <= 40) {
                        const uint32_t off = (wf >> 10) & 0xFFFu;
                        uint32_t wf2 = *reinterpret_cast<const uint32_t*>(pc + f + 4);
                        if (off >= 0x400u && off < 0x900u && wf2 == 0x6F00E400u) {
                            out.gfx_fbo_cache_off = off;
                            break;
                        }
                    }
                }
                if (out.gfx_fbo_cache_off) break;
            }
            if (out.gfx_fbo_cache_off) break;
        }
    }

    // RaceCamera::CreateProjection tanf() call site for adjustable race FOV.
    {
        std::unordered_set<uint64_t> tanf_plts;
        for (const auto& r : exec_ranges) {
            for (uint64_t pc = r.lo; pc + 16 <= r.hi; pc += 4) {
                uint32_t w0 = *reinterpret_cast<const uint32_t*>(pc);
                if ((w0 & 0x9F00001Fu) != 0x90000010u) continue;
                std::string psym;
                uint64_t ptgt = 0;
                if (ResolveA64Plt(mod, exec_ranges, all_ranges, ridx, pc, psym, ptgt) && psym == "tanf") {
                    tanf_plts.insert(pc);
                }
            }
        }
        if (!tanf_plts.empty()) {
            for (const auto& r : exec_ranges) {
                for (uint64_t pc = r.lo + 40; pc + 4 <= r.hi; pc += 4) {
                    uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
                    bool is_link = false;
                    uint64_t tgt = 0;
                    if (!DecodeA64Branch(pc, w, is_link, tgt) || !is_link || !tanf_plts.count(tgt)) continue;
                    // Near/far clamping (two fcsel ..., hi) plus aspect ratio fdiv immediately precede bl tanf.
                    int fcsel_hi = 0;
                    bool has_fdiv = false;
                    for (uint64_t back = 4; back <= 40; back += 4) {
                        uint32_t wb = *reinterpret_cast<const uint32_t*>(pc - back);
                        if ((wb & 0xFFE0FC00u) == 0x1E208C00u) ++fcsel_hi; // fcsel sD, sN, sM, hi
                        if ((wb & 0xFFE0FC00u) == 0x1E201800u) has_fdiv = true; // fdiv sD, sN, sM
                    }
                    if (fcsel_hi >= 2 && has_fdiv && !out.race_fov_tanf_lo) {
                        out.race_fov_tanf_lo = pc - 4ULL;
                        out.race_fov_tanf_hi = pc + 12ULL;
                    }
                    // Render3d::GetProjection: 3 virtual BLR calls precede bl tanf, followed by 2 fmul (near*tan, aspect*h).
                    if (!out.render_fov_tanf_lo && pc >= r.lo + 0x40 && pc + 0x20 <= r.hi) {
                        int blrs = 0;
                        for (uint64_t back = 4; back <= 0x40; back += 4) {
                            uint32_t wb = *reinterpret_cast<const uint32_t*>(pc - back);
                            if ((wb & 0xFFFFFC1Fu) == 0xD63F0000u) ++blrs;
                        }
                        int fmuls = 0;
                        for (uint64_t fwd = 4; fwd <= 0x20; fwd += 4) {
                            uint32_t wf = *reinterpret_cast<const uint32_t*>(pc + fwd);
                            if ((wf & 0xFFE0FC00u) == 0x1E200800u) ++fmuls;
                        }
                        if (blrs >= 3 && fmuls >= 2) {
                            out.render_fov_tanf_lo = pc - 4ULL;
                            out.render_fov_tanf_hi = pc + 12ULL;
                        }
                    }
                    if (out.race_fov_tanf_lo && out.render_fov_tanf_lo) break;
                }
                if (out.race_fov_tanf_lo && out.render_fov_tanf_lo) break;
            }
        }
    }

    // Race HUD entry points for the F9 race HUD hide toggle.
    {
        out.fn_game_draw_hud = FindExportAddr(mod, "_ZN7CGlobal12game_DrawHUDEb");
        if (!out.fn_game_draw_hud) {
            static constexpr char kHudStr[] = "GAMETEXT_TUTORIAL_REVERSE";
            const uint64_t str_va = FindStringVa(all_ranges, kHudStr, sizeof(kHudStr));
            for (uint64_t xref : FindA64StringXrefs(exec_ranges, str_va, 2)) {
                uint64_t entry = FindA64FuncPrologue(exec_ranges, xref, 0x1400);
                if (entry) {
                    out.fn_game_draw_hud = entry;
                    break;
                }
            }
        }

        // HudLayout::Render(RaceCamera const&) & HudLayout::SetupOpponentRender(RaceCamera const&)
        out.fn_hud_layout_render = FindExportAddr(mod, "_ZN9HudLayout6RenderERK10RaceCamera");
        out.fn_hud_setup_opponents = FindExportAddr(mod, "_ZN9HudLayout19SetupOpponentRenderERK10RaceCamera");
        if (!out.fn_hud_layout_render) {
            static constexpr char kPlanesStr[] = ".hudplanes";
            // Search all occurrences of ".hudplanes" because it may appear in multiple sections.
            std::vector<uint64_t> plane_vas;
            for (const auto& r : all_ranges) {
                const auto* base = reinterpret_cast<const uint8_t*>(r.lo);
                const size_t sz = static_cast<size_t>(r.hi - r.lo);
                size_t pos = 0;
                while (pos + sizeof(kPlanesStr) <= sz) {
                    const void* hit = std::memchr(base + pos, '.', sz - pos);
                    if (!hit) break;
                    size_t off = static_cast<size_t>(static_cast<const uint8_t*>(hit) - base);
                    if (off + sizeof(kPlanesStr) <= sz &&
                        std::memcmp(base + off, kPlanesStr, sizeof(kPlanesStr)) == 0) {
                        plane_vas.push_back(r.lo + off);
                    }
                    pos = off + 1;
                }
            }
            for (uint64_t sva : plane_vas) {
                for (uint64_t xref : FindA64StringXrefs(exec_ranges, sva, 4)) {
                    // Scan backwards within 0x200 bytes for function start preceded by ret/brk/tail-branch.
                    uint64_t best = 0;
                    const uint64_t lo = (xref > 0x200) ? (xref - 0x200) : 0;
                    for (uint64_t pc = xref; pc >= lo + 4; pc -= 4) {
                        uint32_t w = 0, wprev = 0;
                        if (!ReadU32(exec_ranges, pc, w) || !ReadU32(exec_ranges, pc - 4, wprev)) break;
                        const bool is_pro = (w & 0xFFC003FFu) == 0xD10003FFu ||
                                            (w & 0x7FC003E0u) == 0x298003E0u ||
                                            (w & 0xFFE00FE0u) == 0xF8000FE0u;
                        const bool prev_end = (wprev == 0xD65F03C0u) ||
                                              ((wprev & 0xFFE0001Fu) == 0xD4200000u) ||
                                              ((wprev & 0xFC000000u) == 0x14000000u);
                        if (is_pro && prev_end) {
                            best = pc;
                            break;
                        }
                    }
                    if (best) {
                        out.fn_hud_layout_render = best;
                        break;
                    }
                }
                if (out.fn_hud_layout_render) break;
            }
        }
        if (out.fn_hud_layout_render && !out.fn_hud_setup_opponents) {
            std::unordered_map<uint64_t, int> after_counts;
            for (const auto& r : exec_ranges) {
                for (uint64_t pc = r.lo; pc + 4 <= r.hi; pc += 4) {
                    uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
                    bool is_link = false;
                    uint64_t tgt = 0;
                    if (!DecodeA64Branch(pc, w, is_link, tgt) || !is_link || tgt != out.fn_hud_layout_render) {
                        continue;
                    }
                    for (uint64_t step = 4; step <= 0x58 && pc + step + 4 <= r.hi; step += 4) {
                        uint32_t w2 = *reinterpret_cast<const uint32_t*>(pc + step);
                        bool l2 = false;
                        uint64_t t2 = 0;
                        if (DecodeA64Branch(pc + step, w2, l2, t2) && l2 && t2 != out.fn_hud_layout_render) {
                            int64_t d = static_cast<int64_t>(t2) - static_cast<int64_t>(out.fn_hud_layout_render);
                            if (d > -0x4000 && d < 0x4000) {
                                after_counts[t2]++;
                                break;
                            }
                        }
                    }
                }
            }
            uint64_t best_opp = 0;
            int best_cnt = 2;
            for (const auto& kv : after_counts) {
                if (kv.second > best_cnt) {
                    best_cnt = kv.second;
                    best_opp = kv.first;
                }
            }
            out.fn_hud_setup_opponents = best_opp;
        }

        // InGameScreen::ShowGameUI & HideAllUI (top-bar pause pill & camera button during active racing).
        out.fn_in_game_show_ui = FindExportAddr(mod, "_ZN12InGameScreen10ShowGameUIEv");
        out.fn_in_game_hide_ui = FindExportAddr(mod, "_ZN12InGameScreen9HideAllUIEv");
        if ((!out.fn_in_game_show_ui || !out.fn_in_game_hide_ui) && out.fn_game_draw_hud) {
            // CGlobal::game_RenderGameplayGui sits immediately after CGlobal::game_DrawHUD.
            // Look for: BL SetBtn; ... BL SetBtn; BL ShowGameUI; BL R1; BL R2; ... BL HideAllUI.
            const uint64_t scan_lo = out.fn_game_draw_hud + 0x500;
            const uint64_t scan_hi = out.fn_game_draw_hud + 0x1000;
            std::vector<std::pair<uint64_t, uint64_t>> bls;
            for (uint64_t pc = scan_lo; pc < scan_hi; pc += 4) {
                uint32_t w = 0;
                if (!ReadU32(exec_ranges, pc, w)) break;
                bool is_link = false;
                uint64_t tgt = 0;
                if (DecodeA64Branch(pc, w, is_link, tgt) && is_link) {
                    bls.emplace_back(pc, tgt);
                }
            }
            for (size_t i = 2; i + 4 < bls.size(); ++i) {
                // Two identical SetButtonEnabled calls followed by ShowGameUI, Render, RenderAfterFSE
                if (bls[i - 2].second != bls[i - 1].second) continue;
                if (bls[i].first - bls[i - 1].first > 0x20) continue;
                const uint64_t show_cand = bls[i].second;
                const uint64_t r1 = bls[i + 1].second;
                const uint64_t r2 = bls[i + 2].second;
                if (bls[i + 1].first - bls[i].first > 0x18 || bls[i + 2].first - bls[i + 1].first > 0x18) continue;
                if (r2 <= r1 || (r2 - r1) > 0x100) continue;
                // Find HideAllUI within the next few BLs (0 < hide - show < 0x400, matching prologue)
                uint32_t s0 = 0;
                if (!ReadU32(exec_ranges, show_cand, s0)) continue;
                for (size_t j = i + 3; j < std::min(bls.size(), i + 7); ++j) {
                    const uint64_t hide_cand = bls[j].second;
                    if (hide_cand > show_cand && (hide_cand - show_cand) < 0x400) {
                        uint32_t h0 = 0;
                        if (ReadU32(exec_ranges, hide_cand, h0) && h0 == s0) {
                            out.fn_in_game_show_ui = show_cand;
                            out.fn_in_game_hide_ui = hide_cand;
                            break;
                        }
                    }
                }
                if (out.fn_in_game_show_ui) break;
            }
        }
    }
}

// ARM32 and Thumb-2 decoders

uint32_t Ror32(uint32_t v, uint32_t r) {
    r &= 31u;
    return r ? ((v >> r) | (v << (32u - r))) : v;
}

bool DecodeA32Branch(uint64_t pc, uint32_t w, bool& is_link, uint32_t& cond, uint64_t& target) {
    if ((w & 0x0E000000u) != 0x0A000000u) return false;
    cond = (w >> 28) & 0xFu;
    if (cond == 0xFu) return false; // BLX imm handled separately if needed
    is_link = (w & 0x01000000u) != 0;
    int32_t imm = static_cast<int32_t>(w & 0x00FFFFFFu);
    if (imm & 0x00800000) imm -= 0x01000000;
    target = static_cast<uint64_t>(static_cast<uint32_t>(pc + 8u + static_cast<uint32_t>(imm << 2)));
    return true;
}

bool DecodeThumb32Branch(uint64_t pc, uint16_t h1, uint16_t h2,
                         bool& is_cond, bool& is_blx, uint32_t& cond, uint64_t& target) {
    if ((h1 & 0xF800u) != 0xF000u) return false;
    const uint32_t S = (h1 >> 10) & 1u;
    const uint32_t J1 = (h2 >> 13) & 1u;
    const uint32_t J2 = (h2 >> 11) & 1u;
    // Unconditional B.W (T4): h2 & 0xD000 == 0x9000
    if ((h2 & 0xD000u) == 0x9000u) {
        const uint32_t I1 = ~(J1 ^ S) & 1u;
        const uint32_t I2 = ~(J2 ^ S) & 1u;
        int32_t imm = static_cast<int32_t>((S << 24) | (I1 << 23) | (I2 << 22) |
                                           ((h1 & 0x3FFu) << 12) | ((h2 & 0x7FFu) << 1));
        if (S) imm -= (1 << 25);
        is_cond = false;
        is_blx = false;
        cond = 14u;
        target = static_cast<uint64_t>(static_cast<uint32_t>(pc + 4u + static_cast<uint32_t>(imm)));
        return true;
    }
    // Conditional B<cc>.W (T3): (h2 & 0xD000) == 0x8000 && ((h1 >> 6) & 0xF) < 14
    if ((h2 & 0xD000u) == 0x8000u && (((h1 >> 6) & 0xFu) < 14u)) {
        int32_t imm = static_cast<int32_t>((S << 20) | (J2 << 19) | (J1 << 18) |
                                           ((h1 & 0x3Fu) << 12) | ((h2 & 0x7FFu) << 1));
        if (S) imm -= (1 << 21);
        is_cond = true;
        is_blx = false;
        cond = (h1 >> 6) & 0xFu;
        target = static_cast<uint64_t>(static_cast<uint32_t>(pc + 4u + static_cast<uint32_t>(imm)));
        return true;
    }
    // BLX imm (T2, Thumb -> ARM): (h2 & 0xD001) == 0xC000
    if ((h2 & 0xD001u) == 0xC000u) {
        const uint32_t I1 = ~(J1 ^ S) & 1u;
        const uint32_t I2 = ~(J2 ^ S) & 1u;
        int32_t imm = static_cast<int32_t>((S << 24) | (I1 << 23) | (I2 << 22) |
                                           ((h1 & 0x3FFu) << 12) | ((h2 & 0x7FEu) << 1));
        if (S) imm -= (1 << 25);
        is_cond = false;
        is_blx = true;
        cond = 14u;
        target = static_cast<uint64_t>(static_cast<uint32_t>(((pc + 4u) & ~3u) + static_cast<uint32_t>(imm)));
        return true;
    }
    return false;
}

bool ResolveA32Plt(const std::vector<AddrRange>& exec_ranges,
                   const RelocIndex& ridx,
                   uint64_t va,
                   std::string& out_sym) {
    uint32_t w0 = 0, w1 = 0, w2 = 0;
    if (!ReadU32(exec_ranges, va, w0) || !ReadU32(exec_ranges, va + 4, w1) ||
        !ReadU32(exec_ranges, va + 8, w2)) {
        return false;
    }
    if ((w0 & 0xFFFFF000u) != 0xE28FC000u ||
        (w1 & 0xFFFFF000u) != 0xE28CC000u ||
        (w2 & 0xFFFFF000u) != 0xE5BCF000u) {
        return false;
    }
    const uint32_t i0 = Ror32(w0 & 0xFFu, ((w0 >> 8) & 0xFu) * 2u);
    const uint32_t i1 = Ror32(w1 & 0xFFu, ((w1 >> 8) & 0xFu) * 2u);
    const uint32_t i2 = w2 & 0xFFFu;
    const uint64_t got_va = static_cast<uint64_t>(static_cast<uint32_t>(va + 8u + i0 + i1 + i2));
    auto it = ridx.plt_got_to_name.find(got_va);
    if (it != ridx.plt_got_to_name.end()) {
        out_sym = it->second;
        return true;
    }
    return false;
}

uint64_t FollowA32TailBranch(const std::vector<AddrRange>& exec_ranges, uint64_t fn_va, bool& out_thumb) {
    if (!fn_va) return 0;
    out_thumb = (fn_va & 1ULL) != 0;
    const uint64_t base = fn_va & ~1ULL;
    if (!out_thumb) {
        for (uint64_t off = 0; off < 0x30; off += 4) {
            uint32_t w = 0;
            if (!ReadU32(exec_ranges, base + off, w)) break;
            if (w == 0xE12FFF1Eu || ((w & 0x0FFF8000u) == 0x08BD8000u)) break;
            bool is_link = false;
            uint32_t cond = 0;
            uint64_t tgt = 0;
            if (DecodeA32Branch(base + off, w, is_link, cond, tgt) && !is_link && cond == 14u &&
                IsReadable(exec_ranges, tgt, 16)) {
                return tgt;
            }
        }
    } else {
        for (uint64_t off = 0; off < 0x28;) {
            uint16_t h1 = 0;
            if (!ReadU16(exec_ranges, base + off, h1)) break;
            if (h1 == 0x4770u || ((h1 & 0xFF00u) == 0xBD00u)) break;
            const bool is_32 = (h1 & 0xF800u) >= 0xE800u;
            if (is_32) {
                uint16_t h2 = 0;
                if (!ReadU16(exec_ranges, base + off + 2, h2)) break;
                bool is_cond = false, is_blx = false;
                uint32_t cond = 0;
                uint64_t tgt = 0;
                if (DecodeThumb32Branch(base + off, h1, h2, is_cond, is_blx, cond, tgt) &&
                    !is_cond && !is_blx && IsReadable(exec_ranges, tgt, 16)) {
                    return tgt;
                }
                off += 4;
            } else {
                off += 2;
            }
        }
    }
    return base;
}

void DiscoverArm32(const LoadedModule& mod,
                   const std::vector<AddrRange>& exec_ranges,
                   const RelocIndex& ridx,
                   Rr3PatchSites& out) {
    out.is_arm32 = true;

    // Menu FPS unlock: usleep inside OnViewRender.
    const uint64_t vr_jni = FindExportAddr(mod, "Java_com_firemint_realracing_MainActivity_onViewRenderJNI");
    bool vr_thumb = false;
    uint64_t on_view_render = FollowA32TailBranch(exec_ranges, vr_jni, vr_thumb);
    if (!on_view_render) {
        on_view_render = FindExportAddr(mod, "_ZN10ndActivity12onViewRenderEP7_JNIEnvii");
        vr_thumb = (on_view_render & 1ULL) != 0;
        on_view_render &= ~1ULL;
    }
    out.is_thumb = vr_thumb;

    if (on_view_render) {
        if (!vr_thumb) {
            for (uint64_t off = 0; off < 0x1000; off += 4) {
                const uint64_t pc = on_view_render + off;
                uint32_t w = 0;
                if (!ReadU32(exec_ranges, pc, w)) break;
                bool is_link = false;
                uint32_t cond = 0;
                uint64_t tgt = 0;
                if (!DecodeA32Branch(pc, w, is_link, cond, tgt) || !is_link) continue;
                std::string sym;
                if (ResolveA32Plt(exec_ranges, ridx, tgt, sym) && sym == "usleep") {
                    out.menu_usleep_lo = pc - 0x20ULL;
                    out.menu_usleep_hi = pc + 0x20ULL;
                    break;
                }
            }
        } else {
            for (uint64_t off = 0; off < 0x1000; off += 2) {
                const uint64_t pc = on_view_render + off;
                uint16_t h1 = 0, h2 = 0;
                if (!ReadU16(exec_ranges, pc, h1) || !ReadU16(exec_ranges, pc + 2, h2)) break;
                bool is_cond = false, is_blx = false;
                uint32_t cond = 0;
                uint64_t tgt = 0;
                if (!DecodeThumb32Branch(pc, h1, h2, is_cond, is_blx, cond, tgt) || !is_blx) continue;
                std::string sym;
                if (ResolveA32Plt(exec_ranges, ridx, tgt, sym) && sym == "usleep") {
                    out.menu_usleep_lo = pc - 0x20ULL;
                    out.menu_usleep_hi = pc + 0x20ULL;
                    break;
                }
            }
        }
    }

    // Resize guard branch inside OnViewChanged.
    const uint64_t vc_jni = FindExportAddr(mod, "Java_com_firemint_realracing_MainActivity_onViewChangedJNI");
    bool vc_thumb = false;
    uint64_t on_view_changed = FollowA32TailBranch(exec_ranges, vc_jni, vc_thumb);
    if (on_view_changed == (vc_jni & ~1ULL)) {
        uint64_t direct = FindExportAddr(mod, "_ZN10ndActivity13onViewChangedEP7_JNIEnviiii");
        if (direct) {
            vc_thumb = (direct & 1ULL) != 0;
            on_view_changed = direct & ~1ULL;
        }
    }

    if (on_view_changed) {
        if (!vc_thumb) {
            for (uint64_t off = 0; off < 0x900; off += 4) {
                const uint64_t pc = on_view_changed + off;
                uint32_t w0 = 0, w1 = 0, w2 = 0;
                if (!ReadU32(exec_ranges, pc, w0) || !ReadU32(exec_ranges, pc + 4, w1) ||
                    !ReadU32(exec_ranges, pc + 8, w2)) {
                    break;
                }
                // ldr rR, [rR, #8]; cmp rR, #0; bne <fwd>
                if ((w0 & 0xFFF00FFFu) != 0xE5900008u) continue;
                const uint32_t reg = (w0 >> 12) & 0xFu;
                if (((w0 >> 16) & 0xFu) != reg) continue;
                if (w1 != (0xE3500000u | (reg << 16))) continue; // cmp rR, #0
                bool is_link = false;
                uint32_t cond = 0;
                uint64_t tgt = 0;
                if (!DecodeA32Branch(pc + 8, w2, is_link, cond, tgt) || is_link || cond != 1u) continue;
                if (tgt <= pc + 8 || tgt > pc + 0x500ULL) continue;
                // Expect indirect vcall (blx r?) within the next 6 instructions.
                for (uint64_t f = 12; f <= 36; f += 4) {
                    uint32_t wf = 0;
                    if (!ReadU32(exec_ranges, pc + f, wf)) break;
                    if ((wf & 0xFFFFFFF0u) == 0xE12FFF30u) {
                        out.resize_skip_insn = pc + 8;
                        break;
                    }
                }
                if (out.resize_skip_insn) break;
            }
        } else {
            for (uint64_t off = 0; off < 0x900; off += 2) {
                const uint64_t pc = on_view_changed + off;
                uint16_t h = 0;
                if (!ReadU16(exec_ranges, pc, h)) break;
                // Thumb-16 ldr r0, [r0, #8] (0x6880), then cmp r0, #0 (0x2800) and bne.w.
                if (h != 0x6880u) continue;
                bool saw_cmp = false;
                for (uint64_t f = 2; f <= 20; f += 2) {
                    uint16_t hf = 0, hf2 = 0;
                    if (!ReadU16(exec_ranges, pc + f, hf)) break;
                    if (hf == 0x2800u) {
                        saw_cmp = true;
                        continue;
                    }
                    if (!saw_cmp) continue;
                    if (!ReadU16(exec_ranges, pc + f + 2, hf2)) break;
                    bool is_cond = false, is_blx = false;
                    uint32_t cond = 0;
                    uint64_t tgt = 0;
                    if (DecodeThumb32Branch(pc + f, hf, hf2, is_cond, is_blx, cond, tgt) &&
                        is_cond && cond == 1u && tgt > pc + f && tgt < pc + f + 0x500ULL) {
                        // Expect indirect vcall (blx r?) within the next 24 bytes.
                        for (uint64_t k = f + 4; k <= f + 24; k += 2) {
                            uint16_t hk = 0;
                            if (!ReadU16(exec_ranges, pc + k, hk)) break;
                            if ((hk & 0xFF87u) == 0x4780u) {
                                out.resize_skip_insn = pc + f;
                                out.resize_skip_is_thumb32 = true;
                                break;
                            }
                        }
                        break;
                    }
                }
                if (out.resize_skip_insn) break;
            }
        }
    }

    // Quality tier selection on unstripped ARM32 builds (ndActivity::loadSettings).
    if (!out.is_thumb) {
        const uint64_t load_sym = FindExportAddr(mod, "_ZN10ndActivity12loadSettingsE14DevicePlatform");
        if (load_sym && (load_sym & 1ULL) == 0) {
            std::unordered_set<uint64_t> targets;
            targets.insert(load_sym);
            for (const auto& r : exec_ranges) {
                for (uint64_t pc = r.lo; pc + 12 <= r.hi; pc += 4) {
                    std::string psym;
                    if (ResolveA32Plt(exec_ranges, ridx, pc, psym) &&
                        psym == "_ZN10ndActivity12loadSettingsE14DevicePlatform") {
                        targets.insert(pc);
                    }
                }
            }
            for (const auto& r : exec_ranges) {
                for (uint64_t pc = r.lo; pc + 4 <= r.hi; pc += 4) {
                    uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
                    bool is_link = false;
                    uint32_t cond = 0;
                    uint64_t tgt = 0;
                    if (!DecodeA32Branch(pc, w, is_link, cond, tgt) || cond != 14u) continue;
                    if (!targets.count(tgt)) continue;
                    for (uint64_t back = 4; back <= 20 && pc >= r.lo + back; back += 4) {
                        uint32_t wb = *reinterpret_cast<const uint32_t*>(pc - back);
                        if (wb == 0xE1A01000u) { // mov r1, r0
                            out.quality_tier_insns.push_back(pc - back);
                            break;
                        }
                    }
                }
            }
        }
    }

    // RaceCamera::CreateProjection tanf() call site for adjustable race FOV.
    {
        std::unordered_set<uint64_t> tanf_plts;
        for (const auto& r : exec_ranges) {
            for (uint64_t pc = r.lo; pc + 12 <= r.hi; pc += 4) {
                std::string psym;
                if (ResolveA32Plt(exec_ranges, ridx, pc, psym) && psym == "tanf") {
                    tanf_plts.insert(pc);
                }
            }
        }
        if (!tanf_plts.empty()) {
            const uint64_t cp_sym = FindExportAddr(mod, "_ZN10RaceCamera16CreateProjectionEv");
            if (cp_sym && (cp_sym & 1ULL) == 0) {
                for (uint64_t off = 0; off < 0x140; off += 4) {
                    const uint64_t pc = cp_sym + off;
                    uint32_t w = 0;
                    if (!ReadU32(exec_ranges, pc, w)) break;
                    bool is_link = false;
                    uint32_t cond = 0;
                    uint64_t tgt = 0;
                    if (DecodeA32Branch(pc, w, is_link, cond, tgt) && is_link && tanf_plts.count(tgt)) {
                        out.race_fov_tanf_lo = pc - 4ULL;
                        out.race_fov_tanf_hi = pc + 12ULL;
                        break;
                    }
                }
            }
            const uint64_t gp_sym = FindExportAddr(mod, "_ZN8Render3d13GetProjectionEv");
            if (gp_sym && (gp_sym & 1ULL) == 0) {
                for (uint64_t off = 0; off < 0x200; off += 4) {
                    const uint64_t pc = gp_sym + off;
                    uint32_t w = 0;
                    if (!ReadU32(exec_ranges, pc, w)) break;
                    bool is_link = false;
                    uint32_t cond = 0;
                    uint64_t tgt = 0;
                    if (DecodeA32Branch(pc, w, is_link, cond, tgt) && is_link && tanf_plts.count(tgt)) {
                        out.render_fov_tanf_lo = pc - 4ULL;
                        out.render_fov_tanf_hi = pc + 12ULL;
                        break;
                    }
                }
            }
            if (out.is_thumb && (!out.race_fov_tanf_lo || !out.render_fov_tanf_lo)) {
                for (const auto& r : exec_ranges) {
                    for (uint64_t pc = r.lo + 0x38; pc + 4 <= r.hi; pc += 2) {
                        uint16_t h1 = 0, h2 = 0;
                        std::memcpy(&h1, reinterpret_cast<const void*>(pc), 2);
                        std::memcpy(&h2, reinterpret_cast<const void*>(pc + 2), 2);
                        bool is_cond = false, is_blx = false;
                        uint32_t cond = 0;
                        uint64_t tgt = 0;
                        if (!DecodeThumb32Branch(pc, h1, h2, is_cond, is_blx, cond, tgt) ||
                            !is_blx || !tanf_plts.count(tgt)) {
                            continue;
                        }
                        if (!out.race_fov_tanf_lo) {
                            bool has_it_hi = false;
                            bool has_vdiv = false;
                            for (uint64_t back = 2; back <= 20; back += 2) {
                                uint16_t b1 = 0, b2 = 0;
                                std::memcpy(&b1, reinterpret_cast<const void*>(pc - back), 2);
                                if (b1 == 0xBF88u) has_it_hi = true; // it hi
                                if (back >= 4) {
                                    std::memcpy(&b2, reinterpret_cast<const void*>(pc - back + 2), 2);
                                    if ((b1 & 0xFFB0u) == 0xEE80u && (b2 & 0x0F50u) == 0x0A00u) {
                                        has_vdiv = true; // vdiv.f32
                                    }
                                }
                            }
                            if (has_it_hi && has_vdiv) {
                                out.race_fov_tanf_lo = pc - 4ULL;
                                out.race_fov_tanf_hi = pc + 12ULL;
                            }
                        }
                        if (!out.render_fov_tanf_lo) {
                            int blxr = 0;
                            for (uint64_t back = 2; back <= 0x38; back += 2) {
                                uint16_t b1 = 0;
                                std::memcpy(&b1, reinterpret_cast<const void*>(pc - back), 2);
                                if ((b1 & 0xFF87u) == 0x4780u) ++blxr; // blx reg
                            }
                            if (blxr >= 2) {
                                out.render_fov_tanf_lo = pc - 4ULL;
                                out.render_fov_tanf_hi = pc + 12ULL;
                            }
                        }
                        if (out.race_fov_tanf_lo && out.render_fov_tanf_lo) break;
                    }
                    if (out.race_fov_tanf_lo && out.render_fov_tanf_lo) break;
                }
            }
        }
    }

    // Race HUD entry points on unstripped ARM32 builds.
    out.fn_game_draw_hud = FindExportAddr(mod, "_ZN7CGlobal12game_DrawHUDEb");
    out.fn_hud_layout_render = FindExportAddr(mod, "_ZN9HudLayout6RenderERK10RaceCamera");
    out.fn_hud_setup_opponents = FindExportAddr(mod, "_ZN9HudLayout19SetupOpponentRenderERK10RaceCamera");
    out.fn_in_game_show_ui = FindExportAddr(mod, "_ZN12InGameScreen10ShowGameUIEv");
    out.fn_in_game_hide_ui = FindExportAddr(mod, "_ZN12InGameScreen9HideAllUIEv");
    if (!out.fn_in_game_hide_ui) {
        out.fn_in_game_hide_ui = FindExportAddr(mod, "_ZN12InGameScreen11HideButtonsEv");
    }
}

} // namespace

Rr3PatchSites DiscoverRr3PatchSites(const LoadedModule& mod) {
    Rr3PatchSites out;
    if (!mod.base || mod.map_size < 64) return out;
    const auto exec_ranges = GetLoadRanges(mod, /*exec_only=*/true);
    const auto all_ranges = GetLoadRanges(mod, /*exec_only=*/false);
    if (exec_ranges.empty()) return out;

    const RelocIndex ridx = BuildRelocIndex(mod);
    if (mod.is_elf32) {
        DiscoverArm32(mod, exec_ranges, ridx, out);
    } else {
        DiscoverArm64(mod, exec_ranges, all_ranges, ridx, out);
    }
    return out;
}

bool Rr3PatchSites::ApplyResizeSkipPatch() const {
    if (!resize_skip_insn) return false;
    if (!is_arm32) {
        auto* p = reinterpret_cast<uint32_t*>(resize_skip_insn);
        if ((*p & 0xFF000000u) != 0xB5000000u) return false; // verify cbnz xR
        *p = 0xD503201Fu; // nop
        return true;
    }
    if (!resize_skip_is_thumb32) {
        auto* p = reinterpret_cast<uint32_t*>(resize_skip_insn);
        if ((*p & 0xFF000000u) != 0x1A000000u) return false; // verify bne
        *p = 0xE320F000u; // nop (ARM)
        return true;
    }
    // Replace 32-bit Thumb-2 bne.w with two 16-bit Thumb NOPs (0xBF00, 0xBF00).
    uint16_t h[2] = {};
    std::memcpy(h, reinterpret_cast<const void*>(resize_skip_insn), 4);
    if ((h[0] & 0xFBC0u) != 0xF040u || (h[1] & 0xD000u) != 0x8000u) return false;
    h[0] = 0xBF00u;
    h[1] = 0xBF00u;
    std::memcpy(reinterpret_cast<void*>(resize_skip_insn), h, 4);
    return true;
}

size_t Rr3PatchSites::ApplyQualityTierPatch(uint32_t tier) const {
    if (tier > 4u) tier = 4u;
    size_t patched = 0;
    for (uint64_t va : quality_tier_insns) {
        if (!va) continue;
        auto* p = reinterpret_cast<uint32_t*>(va);
        if (!is_arm32) {
            if (*p == 0x2A0003E1u) { // mov w1, w0
                *p = 0x52800001u | (tier << 5); // mov w1, #<tier>
                ++patched;
            }
        } else if (!is_thumb) {
            if (*p == 0xE1A01000u) { // mov r1, r0
                *p = 0xE3A01000u | tier; // mov r1, #<tier>
                ++patched;
            }
        }
    }
    return patched;
}

bool Rr3PatchSites::ApplySkip2048Patch() const {
    if (!skip_2048_insn || is_arm32) return false;
    auto* p = reinterpret_cast<uint32_t*>(skip_2048_insn);
    if ((*p & 0xFF00001Fu) != 0x54000008u) return false; // verify b.hi
    *p = 0xD503201Fu; // nop
    return true;
}

uint64_t Rr3PatchSites::ResolveDeviceSettingsPtr() const {
    if (!dev_cfg_got || is_arm32) return 0;
    auto* pp_root = *reinterpret_cast<uint64_t**>(dev_cfg_got);
    uint64_t ptr = pp_root ? *pp_root : 0;
    if (!ptr) return 0;
    if (dev_cfg_member_off != 0) {
        ptr = *reinterpret_cast<uint64_t*>(ptr + dev_cfg_member_off);
    }
    return ptr;
}

std::string Rr3PatchSites::FormatSummary(uint64_t load_bias) const {
    auto rel = [load_bias](uint64_t va) -> unsigned long long {
        return va >= load_bias ? static_cast<unsigned long long>(va - load_bias) : 0ULL;
    };
    char buf[512];
    std::snprintf(
        buf, sizeof(buf),
        "arch=%s usleep=0x%llx fov=0x%llx(ren=0x%llx) hud=0x%llx(lay=0x%llx/opp=0x%llx/ui=0x%llx->0x%llx) resize=0x%llx tier=%zu skip2048=0x%llx optFlag=0x%llx "
        "devCfg=0x%llx(+0x%x/ss=0x%x/pix=0x%x/lod=0x%x) scr=0x%llx gfx=0x%llx(fbo=0x%x) layout=0x%llx(set=0x%llx)",
        is_arm32 ? (is_thumb ? "thumb2" : "arm32") : "arm64",
        menu_usleep_lo ? rel((menu_usleep_lo + menu_usleep_hi) / 2) : 0ULL,
        race_fov_tanf_lo ? rel(race_fov_tanf_lo + 4ULL) : 0ULL,
        render_fov_tanf_lo ? rel(render_fov_tanf_lo + 4ULL) : 0ULL,
        rel(fn_game_draw_hud & ~1ULL),
        rel(fn_hud_layout_render & ~1ULL),
        rel(fn_hud_setup_opponents & ~1ULL),
        rel(fn_in_game_show_ui & ~1ULL),
        rel(fn_in_game_hide_ui & ~1ULL),
        rel(resize_skip_insn),
        quality_tier_insns.size(),
        rel(skip_2048_insn),
        rel(optimized_logic_flag),
        rel(dev_cfg_got), dev_cfg_member_off, dev_scene_scale_off, dev_pix_thresh_off, dev_opp_lod_off,
        rel(g_screen_got), rel(g_gfx_got), gfx_fbo_cache_off,
        rel(g_gui_layout_got), rel(fn_gui_set_dims));
    return std::string(buf);
}
