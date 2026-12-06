#include "elf_loader.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace {

#pragma pack(push, 1)
struct Elf64Ehdr {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct Elf64Phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

struct Elf64Shdr {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
};

struct Elf64Sym {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
};

struct Elf64Rela {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
};

struct Elf64Dyn {
    int64_t d_tag;
    uint64_t d_val;
};

struct Elf32Ehdr {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct Elf32Phdr {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
};

struct Elf32Shdr {
    uint32_t sh_name;
    uint32_t sh_type;
    uint32_t sh_flags;
    uint32_t sh_addr;
    uint32_t sh_offset;
    uint32_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint32_t sh_addralign;
    uint32_t sh_entsize;
};

struct Elf32Sym {
    uint32_t st_name;
    uint32_t st_value;
    uint32_t st_size;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
};

struct Elf32Rel {
    uint32_t r_offset;
    uint32_t r_info;
};

struct Elf32Rela {
    uint32_t r_offset;
    uint32_t r_info;
    int32_t r_addend;
};

struct Elf32Dyn {
    int32_t d_tag;
    uint32_t d_val;
};
#pragma pack(pop)

constexpr uint16_t EM_ARM = 40;
constexpr uint16_t EM_AARCH64 = 183;
constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PT_PHDR = 6;
constexpr uint32_t PT_ARM_EXIDX = 0x70000001u;

constexpr int64_t DT_NULL = 0;
constexpr int64_t DT_NEEDED = 1;
constexpr int64_t DT_INIT = 12;
constexpr int64_t DT_SONAME = 14;
constexpr int64_t DT_INIT_ARRAY = 25;
constexpr int64_t DT_INIT_ARRAYSZ = 27;

constexpr uint32_t R_AARCH64_ABS64 = 257;
constexpr uint32_t R_AARCH64_GLOB_DAT = 1025;
constexpr uint32_t R_AARCH64_JUMP_SLOT = 1026;
constexpr uint32_t R_AARCH64_RELATIVE = 1027;

constexpr uint32_t R_ARM_NONE = 0;
constexpr uint32_t R_ARM_ABS32 = 2;
constexpr uint32_t R_ARM_COPY = 20;
constexpr uint32_t R_ARM_GLOB_DAT = 21;
constexpr uint32_t R_ARM_JUMP_SLOT = 22;
constexpr uint32_t R_ARM_RELATIVE = 23;

constexpr uint8_t STB_WEAK = 2;

uint64_t AlignDown(uint64_t v, uint64_t a) { return v & ~(a - 1); }
uint64_t AlignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

} // namespace

ElfLoader::ElfLoader(CpuRuntime& cpu) : cpu_(cpu) {}

ElfLoader::~ElfLoader() {
    for (auto& m : modules_) {
        if (m.base) {
            cpu_.FreeVirtual(m.base);
            m.base = nullptr;
        }
    }
}

bool ElfLoader::DetectElfArch(const std::filesystem::path& path, GuestArch& out_arch) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    uint8_t hdr[24]{};
    in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (in.gcount() < 20) return false;
    if (std::memcmp(hdr, "\x7f""ELF", 4) != 0) return false;
    uint16_t machine = 0;
    std::memcpy(&machine, hdr + 18, 2);
    if (hdr[4] == 2 && machine == EM_AARCH64) {
        out_arch = GuestArch::Arm64;
        return true;
    }
    if (hdr[4] == 1 && machine == EM_ARM) {
        out_arch = GuestArch::Arm32;
        return true;
    }
    return false;
}

std::string ElfLoader::ComputeBufferSha256(const uint8_t* data, size_t size) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return {};
    }

    size_t offset = 0;
    constexpr size_t kChunk = 16u * 1024u * 1024u;
    while (offset < size) {
        const size_t step = std::min(kChunk, size - offset);
        BCryptHashData(hash, const_cast<PUCHAR>(data + offset), static_cast<ULONG>(step), 0);
        offset += step;
    }

    uint8_t digest[32]{};
    BCryptFinishHash(hash, digest, sizeof(digest), 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0xFu]);
    }
    return out;
}

std::string ElfLoader::ComputeFileSha256(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return {};
    }

    std::vector<uint8_t> buf(64 * 1024);
    while (in.good()) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        auto got = in.gcount();
        if (got > 0) {
            BCryptHashData(hash, buf.data(), static_cast<ULONG>(got), 0);
        }
    }

    uint8_t digest[32]{};
    BCryptFinishHash(hash, digest, sizeof(digest), 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (uint8_t b : digest) {
        oss << std::setw(2) << static_cast<int>(b);
    }
    return oss.str();
}

uint64_t ElfLoader::RegisterHostFunction(const std::string& name, SvcHandlerFn handler) {
    uint64_t stub = cpu_.AllocateSvcStub(name, std::move(handler));
    host_symbols_[name] = stub;
    return stub;
}

void ElfLoader::RegisterHostAddress(const std::string& name, uint64_t guest_addr) {
    host_symbols_[name] = guest_addr;
}

void ElfLoader::RegisterHostData(const std::string& name, void* host_ptr) {
    uint64_t addr = reinterpret_cast<uint64_t>(host_ptr);
    if (cpu_.IsArm32() && addr >= 0x100000000ULL) {
        std::fprintf(stderr, "[ELF WARN] Host data '%s' at 0x%llx exceeds 32-bit address space!\n",
                     name.c_str(), static_cast<unsigned long long>(addr));
    }
    host_symbols_[name] = addr;
}

LoadedModule* ElfLoader::LoadModule(const std::filesystem::path& path) {
    auto p_utf8 = [](const std::filesystem::path& p) {
        const auto u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    };
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        std::fprintf(stderr, "[ELF] Failed to open %s\n", p_utf8(path).c_str());
        return nullptr;
    }
    const auto file_size = static_cast<size_t>(in.tellg());
    in.seekg(0);
    std::vector<uint8_t> file_data(file_size);
    in.read(reinterpret_cast<char*>(file_data.data()), static_cast<std::streamsize>(file_size));
    in.close();

    if (file_size < sizeof(Elf32Ehdr) || std::memcmp(file_data.data(), "\x7f""ELF", 4) != 0) {
        std::fprintf(stderr, "[ELF] Invalid ELF header: %s\n", p_utf8(path).c_str());
        return nullptr;
    }

    const uint8_t ei_class = file_data[4];
    if (ei_class == 1) {
        // ---- ARMv7 ELF32 ----
        if (!cpu_.IsArm32()) {
            std::fprintf(stderr, "[ELF] ELF32 module %s loaded into Arm64 CpuRuntime\n", p_utf8(path).c_str());
            return nullptr;
        }
        Elf32Ehdr ehdr{};
        std::memcpy(&ehdr, file_data.data(), sizeof(ehdr));
        if (ehdr.e_machine != EM_ARM) {
            std::fprintf(stderr, "[ELF] Not an ARM32 ELF32 (e_machine=%u): %s\n", ehdr.e_machine, p_utf8(path).c_str());
            return nullptr;
        }

        LoadedModule mod;
        mod.is_elf32 = true;
        mod.path = path;
        mod.name = p_utf8(path.filename());
        mod.sha256_hex = ComputeBufferSha256(file_data.data(), file_data.size());
        mod.phnum = ehdr.e_phnum;
        mod.phentsize = ehdr.e_phentsize;

        uint64_t min_va = UINT64_MAX;
        uint64_t max_va = 0;
        for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
            Elf32Phdr ph{};
            std::memcpy(&ph, file_data.data() + ehdr.e_phoff + static_cast<size_t>(i) * ehdr.e_phentsize, sizeof(ph));
            ElfSegmentInfo seg{};
            seg.p_type = ph.p_type;
            seg.p_flags = ph.p_flags;
            seg.p_offset = ph.p_offset;
            seg.p_vaddr = ph.p_vaddr;
            seg.p_paddr = ph.p_paddr;
            seg.p_filesz = ph.p_filesz;
            seg.p_memsz = ph.p_memsz;
            seg.p_align = ph.p_align;
            mod.phdrs.push_back(seg);
            if (ph.p_type == PT_LOAD) {
                min_va = std::min(min_va, AlignDown(ph.p_vaddr, 0x1000));
                max_va = std::max(max_va, AlignUp(static_cast<uint64_t>(ph.p_vaddr) + ph.p_memsz, 0x1000));
            }
        }

        if (min_va >= max_va) return nullptr;
        mod.min_vaddr = min_va;
        mod.map_size = AlignUp(max_va - min_va, 0x10000);
        mod.base = static_cast<uint8_t*>(cpu_.AllocVirtual(static_cast<size_t>(mod.map_size)));
        if (!mod.base) {
            std::fprintf(stderr, "[ELF32] AllocVirtual failed (%llu bytes) for %s\n",
                         static_cast<unsigned long long>(mod.map_size), mod.name.c_str());
            return nullptr;
        }
        mod.load_bias = reinterpret_cast<uint64_t>(mod.base) - min_va;

        for (const auto& ph : mod.phdrs) {
            if (ph.p_type == PT_LOAD && ph.p_filesz > 0) {
                std::memcpy(reinterpret_cast<void*>(mod.load_bias + ph.p_vaddr),
                            file_data.data() + ph.p_offset,
                            static_cast<size_t>(ph.p_filesz));
            } else if (ph.p_type == PT_PHDR) {
                mod.phdr_guest_addr = mod.load_bias + ph.p_vaddr;
            } else if (ph.p_type == PT_ARM_EXIDX) {
                mod.exidx_guest_addr = mod.load_bias + ph.p_vaddr;
                mod.exidx_size = ph.p_filesz;
            }
        }
        if (mod.phdr_guest_addr == 0) {
            mod.phdr_guest_addr = mod.load_bias + ehdr.e_phoff;
        }

        std::vector<Elf32Shdr> shdrs(ehdr.e_shnum);
        for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
            std::memcpy(&shdrs[i], file_data.data() + ehdr.e_shoff + static_cast<size_t>(i) * ehdr.e_shentsize, sizeof(Elf32Shdr));
            // Register immutable allocated non-writable, non-executable sections (e.g. .rodata) for JIT constant folding.
            if ((shdrs[i].sh_flags & 0x7u) == 0x2u && shdrs[i].sh_addr != 0 && shdrs[i].sh_size > 0) {
                cpu_.AddReadOnlyRange(mod.load_bias + shdrs[i].sh_addr,
                                      mod.load_bias + shdrs[i].sh_addr + shdrs[i].sh_size);
            }
        }
        const char* shstr = (ehdr.e_shstrndx < ehdr.e_shnum)
                                ? reinterpret_cast<const char*>(file_data.data() + shdrs[ehdr.e_shstrndx].sh_offset)
                                : "";
        auto find_sec = [&](const char* target) -> const Elf32Shdr* {
            for (const auto& s : shdrs) {
                if (std::strcmp(shstr + s.sh_name, target) == 0) return &s;
            }
            return nullptr;
        };

        const Elf32Shdr* sec_dynstr = find_sec(".dynstr");
        const Elf32Shdr* sec_dynsym = find_sec(".dynsym");
        const Elf32Shdr* sec_dynamic = find_sec(".dynamic");
        const Elf32Shdr* sec_rel_dyn = find_sec(".rel.dyn");
        const Elf32Shdr* sec_rel_plt = find_sec(".rel.plt");
        const Elf32Shdr* sec_rela_dyn = find_sec(".rela.dyn");
        const Elf32Shdr* sec_rela_plt = find_sec(".rela.plt");

        const char* dynstr = sec_dynstr ? reinterpret_cast<const char*>(file_data.data() + sec_dynstr->sh_offset) : "";

        if (sec_dynsym && sec_dynstr) {
            const size_t cnt = static_cast<size_t>(sec_dynsym->sh_size / sizeof(Elf32Sym));
            mod.dynsyms.reserve(cnt);
            for (size_t i = 0; i < cnt; ++i) {
                Elf32Sym s{};
                std::memcpy(&s, file_data.data() + sec_dynsym->sh_offset + i * sizeof(Elf32Sym), sizeof(Elf32Sym));
                LoadedModule::RawSym rs;
                rs.name = dynstr + s.st_name;
                rs.value = s.st_value;
                rs.size = s.st_size;
                rs.info = s.st_info;
                rs.shndx = s.st_shndx;
                if (rs.shndx != 0 && !rs.name.empty()) {
                    uint8_t bind = rs.info >> 4;
                    auto it = mod.exports.find(rs.name);
                    if (it == mod.exports.end() || bind != STB_WEAK) {
                        mod.exports[rs.name] = mod.load_bias + rs.value;
                    }
                }
                mod.dynsyms.push_back(std::move(rs));
            }
        }

        auto read_rel32 = [&](const Elf32Shdr* sec, std::vector<LoadedModule::RawRela>& out) {
            if (!sec) return;
            const size_t cnt = static_cast<size_t>(sec->sh_size / sizeof(Elf32Rel));
            out.reserve(out.size() + cnt);
            for (size_t i = 0; i < cnt; ++i) {
                Elf32Rel r{};
                std::memcpy(&r, file_data.data() + sec->sh_offset + i * sizeof(Elf32Rel), sizeof(Elf32Rel));
                LoadedModule::RawRela rr;
                rr.offset = r.r_offset;
                rr.type = r.r_info & 0xFFu;
                rr.sym_idx = r.r_info >> 8;
                rr.addend = 0;
                rr.has_explicit_addend = false;
                out.push_back(rr);
            }
        };
        auto read_rela32 = [&](const Elf32Shdr* sec, std::vector<LoadedModule::RawRela>& out) {
            if (!sec) return;
            const size_t cnt = static_cast<size_t>(sec->sh_size / sizeof(Elf32Rela));
            out.reserve(out.size() + cnt);
            for (size_t i = 0; i < cnt; ++i) {
                Elf32Rela r{};
                std::memcpy(&r, file_data.data() + sec->sh_offset + i * sizeof(Elf32Rela), sizeof(Elf32Rela));
                LoadedModule::RawRela rr;
                rr.offset = r.r_offset;
                rr.type = r.r_info & 0xFFu;
                rr.sym_idx = r.r_info >> 8;
                rr.addend = r.r_addend;
                rr.has_explicit_addend = true;
                out.push_back(rr);
            }
        };
        read_rel32(sec_rel_dyn, mod.rela_dyn);
        read_rela32(sec_rela_dyn, mod.rela_dyn);
        read_rel32(sec_rel_plt, mod.rela_plt);
        read_rela32(sec_rela_plt, mod.rela_plt);

        uint64_t init_array_va = 0;
        uint64_t init_array_sz = 0;
        if (sec_dynamic && sec_dynstr) {
            const size_t cnt = static_cast<size_t>(sec_dynamic->sh_size / sizeof(Elf32Dyn));
            for (size_t i = 0; i < cnt; ++i) {
                Elf32Dyn d{};
                std::memcpy(&d, file_data.data() + sec_dynamic->sh_offset + i * sizeof(Elf32Dyn), sizeof(Elf32Dyn));
                if (d.d_tag == DT_NULL) break;
                if (d.d_tag == DT_NEEDED) mod.needed.emplace_back(dynstr + d.d_val);
                else if (d.d_tag == DT_SONAME) mod.name = dynstr + d.d_val;
                else if (d.d_tag == DT_INIT && d.d_val != 0) mod.init_func = mod.load_bias + d.d_val;
                else if (d.d_tag == DT_INIT_ARRAY) init_array_va = d.d_val;
                else if (d.d_tag == DT_INIT_ARRAYSZ) init_array_sz = d.d_val;
            }
        }

        if (init_array_va != 0 && init_array_sz > 0) {
            const size_t n = static_cast<size_t>(init_array_sz / 4);
            mod.init_array.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                mod.init_array.push_back(mod.load_bias + init_array_va + i * 4);
            }
        }

        modules_.push_back(std::move(mod));
        return &modules_.back();
    }

    // ---- AArch64 ELF64 ----
    if (file_size < sizeof(Elf64Ehdr)) return nullptr;
    Elf64Ehdr ehdr{};
    std::memcpy(&ehdr, file_data.data(), sizeof(ehdr));
    if (ehdr.e_ident[4] != 2 || ehdr.e_machine != EM_AARCH64) {
        std::fprintf(stderr, "[ELF] Not an AArch64 ELF64: %s\n", p_utf8(path).c_str());
        return nullptr;
    }
    if (cpu_.IsArm32()) {
        std::fprintf(stderr, "[ELF] ELF64 module %s loaded into Arm32 CpuRuntime\n", p_utf8(path).c_str());
        return nullptr;
    }

    LoadedModule mod;
    mod.is_elf32 = false;
    mod.path = path;
    mod.name = p_utf8(path.filename());
    mod.sha256_hex = ComputeBufferSha256(file_data.data(), file_data.size());
    mod.phnum = ehdr.e_phnum;
    mod.phentsize = ehdr.e_phentsize;

    uint64_t min_va = UINT64_MAX;
    uint64_t max_va = 0;
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        Elf64Phdr ph{};
        std::memcpy(&ph, file_data.data() + ehdr.e_phoff + static_cast<size_t>(i) * ehdr.e_phentsize, sizeof(ph));
        ElfSegmentInfo seg{};
        seg.p_type = ph.p_type;
        seg.p_flags = ph.p_flags;
        seg.p_offset = ph.p_offset;
        seg.p_vaddr = ph.p_vaddr;
        seg.p_paddr = ph.p_paddr;
        seg.p_filesz = ph.p_filesz;
        seg.p_memsz = ph.p_memsz;
        seg.p_align = ph.p_align;
        mod.phdrs.push_back(seg);
        if (ph.p_type == PT_LOAD) {
            min_va = std::min(min_va, AlignDown(ph.p_vaddr, 0x1000));
            max_va = std::max(max_va, AlignUp(ph.p_vaddr + ph.p_memsz, 0x1000));
        }
    }

    if (min_va >= max_va) return nullptr;
    mod.min_vaddr = min_va;
    mod.map_size = AlignUp(max_va - min_va, 0x10000);
    mod.base = static_cast<uint8_t*>(cpu_.AllocVirtual(static_cast<size_t>(mod.map_size)));
    if (!mod.base) {
        std::fprintf(stderr, "[ELF] VirtualAlloc failed (%llu bytes) for %s\n",
                     static_cast<unsigned long long>(mod.map_size), mod.name.c_str());
        return nullptr;
    }
    mod.load_bias = reinterpret_cast<uint64_t>(mod.base) - min_va;

    for (const auto& ph : mod.phdrs) {
        if (ph.p_type == PT_LOAD && ph.p_filesz > 0) {
            std::memcpy(reinterpret_cast<void*>(mod.load_bias + ph.p_vaddr),
                        file_data.data() + ph.p_offset,
                        static_cast<size_t>(ph.p_filesz));
        }
        if (ph.p_type == PT_PHDR) {
            mod.phdr_guest_addr = mod.load_bias + ph.p_vaddr;
        }
    }
    if (mod.phdr_guest_addr == 0) {
        mod.phdr_guest_addr = mod.load_bias + ehdr.e_phoff;
    }

    std::vector<Elf64Shdr> shdrs(ehdr.e_shnum);
    for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
        std::memcpy(&shdrs[i], file_data.data() + ehdr.e_shoff + static_cast<size_t>(i) * ehdr.e_shentsize, sizeof(Elf64Shdr));
        // Register immutable allocated non-writable, non-executable sections (e.g. .rodata) for JIT constant folding.
        if ((shdrs[i].sh_flags & 0x7ULL) == 0x2ULL && shdrs[i].sh_addr != 0 && shdrs[i].sh_size > 0) {
            cpu_.AddReadOnlyRange(mod.load_bias + shdrs[i].sh_addr,
                                  mod.load_bias + shdrs[i].sh_addr + shdrs[i].sh_size);
        }
    }
    const auto& shstr_hdr = shdrs[ehdr.e_shstrndx];
    const char* shstr = reinterpret_cast<const char*>(file_data.data() + shstr_hdr.sh_offset);

    auto find_sec = [&](const char* target) -> const Elf64Shdr* {
        for (const auto& s : shdrs) {
            if (std::strcmp(shstr + s.sh_name, target) == 0) return &s;
        }
        return nullptr;
    };

    const Elf64Shdr* sec_dynstr = find_sec(".dynstr");
    const Elf64Shdr* sec_dynsym = find_sec(".dynsym");
    const Elf64Shdr* sec_dynamic = find_sec(".dynamic");
    const Elf64Shdr* sec_rela_dyn = find_sec(".rela.dyn");
    const Elf64Shdr* sec_rela_plt = find_sec(".rela.plt");

    const char* dynstr = sec_dynstr ? reinterpret_cast<const char*>(file_data.data() + sec_dynstr->sh_offset) : "";

    if (sec_dynsym && sec_dynstr) {
        const size_t cnt = static_cast<size_t>(sec_dynsym->sh_size / sizeof(Elf64Sym));
        mod.dynsyms.reserve(cnt);
        for (size_t i = 0; i < cnt; ++i) {
            Elf64Sym s{};
            std::memcpy(&s, file_data.data() + sec_dynsym->sh_offset + i * sizeof(Elf64Sym), sizeof(Elf64Sym));
            LoadedModule::RawSym rs;
            rs.name = dynstr + s.st_name;
            rs.value = s.st_value;
            rs.size = s.st_size;
            rs.info = s.st_info;
            rs.shndx = s.st_shndx;
            if (rs.shndx != 0 && !rs.name.empty()) {
                uint8_t bind = rs.info >> 4;
                auto it = mod.exports.find(rs.name);
                if (it == mod.exports.end() || bind != STB_WEAK) {
                    mod.exports[rs.name] = mod.load_bias + rs.value;
                }
            }
            mod.dynsyms.push_back(std::move(rs));
        }
    }

    auto read_rela = [&](const Elf64Shdr* sec, std::vector<LoadedModule::RawRela>& out) {
        if (!sec) return;
        const size_t cnt = static_cast<size_t>(sec->sh_size / sizeof(Elf64Rela));
        out.reserve(cnt);
        for (size_t i = 0; i < cnt; ++i) {
            Elf64Rela r{};
            std::memcpy(&r, file_data.data() + sec->sh_offset + i * sizeof(Elf64Rela), sizeof(Elf64Rela));
            LoadedModule::RawRela rr;
            rr.offset = r.r_offset;
            rr.type = static_cast<uint32_t>(r.r_info & 0xFFFFFFFFULL);
            rr.sym_idx = static_cast<uint32_t>(r.r_info >> 32);
            rr.addend = r.r_addend;
            rr.has_explicit_addend = true;
            out.push_back(rr);
        }
    };
    read_rela(sec_rela_dyn, mod.rela_dyn);
    read_rela(sec_rela_plt, mod.rela_plt);

    uint64_t init_array_va = 0;
    uint64_t init_array_sz = 0;
    if (sec_dynamic && sec_dynstr) {
        const size_t cnt = static_cast<size_t>(sec_dynamic->sh_size / sizeof(Elf64Dyn));
        for (size_t i = 0; i < cnt; ++i) {
            Elf64Dyn d{};
            std::memcpy(&d, file_data.data() + sec_dynamic->sh_offset + i * sizeof(Elf64Dyn), sizeof(Elf64Dyn));
            if (d.d_tag == DT_NULL) break;
            if (d.d_tag == DT_NEEDED) mod.needed.emplace_back(dynstr + d.d_val);
            else if (d.d_tag == DT_SONAME) mod.name = dynstr + d.d_val;
            else if (d.d_tag == DT_INIT && d.d_val != 0) mod.init_func = mod.load_bias + d.d_val;
            else if (d.d_tag == DT_INIT_ARRAY) init_array_va = d.d_val;
            else if (d.d_tag == DT_INIT_ARRAYSZ) init_array_sz = d.d_val;
        }
    }

    if (init_array_va != 0 && init_array_sz > 0) {
        const size_t n = static_cast<size_t>(init_array_sz / 8);
        mod.init_array.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            mod.init_array.push_back(mod.load_bias + init_array_va + i * 8);
        }
    }

    modules_.push_back(std::move(mod));
    return &modules_.back();
}

uint64_t ElfLoader::ResolveSymbol(const std::string& name, bool is_weak, std::vector<std::string>* unresolved) {
    if (auto it = host_symbols_.find(name); it != host_symbols_.end()) {
        return it->second;
    }
    for (const auto& m : modules_) {
        if (auto it = m.exports.find(name); it != m.exports.end()) {
            return it->second;
        }
    }
    if (is_weak) {
        return 0;
    }
    if (auto it = unresolved_stubs_.find(name); it != unresolved_stubs_.end()) {
        return it->second;
    }
    if (unresolved) {
        unresolved->push_back(name);
    }
    std::string sym_copy = name;
    uint64_t stub = cpu_.AllocateSvcStub("UNRESOLVED:" + name, [sym_copy](CpuContext& ctx) {
        std::fprintf(stderr,
                     "[UNRESOLVED SYMBOL CALL] %s (LR=0x%016llx X0=0x%llx X1=0x%llx X2=0x%llx)\n",
                     sym_copy.c_str(),
                     static_cast<unsigned long long>(ctx.GetLR()),
                     static_cast<unsigned long long>(ctx.GetX(0)),
                     static_cast<unsigned long long>(ctx.GetX(1)),
                     static_cast<unsigned long long>(ctx.GetX(2)));
        std::fflush(stderr);
        ctx.SetX(0, 0);
    });
    unresolved_stubs_[name] = stub;
    return stub;
}

size_t ElfLoader::ApplyRelocations(std::vector<std::string>* out_unresolved) {
    std::vector<std::string> local_unresolved;

    auto apply_list_64 = [&](LoadedModule& m, const std::vector<LoadedModule::RawRela>& list) {
        for (const auto& r : list) {
            auto* slot = reinterpret_cast<uint64_t*>(m.load_bias + r.offset);
            switch (r.type) {
                case R_AARCH64_RELATIVE:
                    *slot = static_cast<uint64_t>(static_cast<int64_t>(m.load_bias) + r.addend);
                    break;
                case R_AARCH64_ABS64:
                case R_AARCH64_GLOB_DAT:
                case R_AARCH64_JUMP_SLOT: {
                    const auto& sym = m.dynsyms.at(r.sym_idx);
                    bool is_weak = ((sym.info >> 4) == STB_WEAK);
                    uint64_t target = sym.name.empty()
                                          ? (m.load_bias + sym.value)
                                          : ResolveSymbol(sym.name, is_weak, &local_unresolved);
                    *slot = static_cast<uint64_t>(static_cast<int64_t>(target) + r.addend);
                    break;
                }
                default:
                    std::fprintf(stderr, "[ELF FATAL] Unsupported AArch64 reloc type %u in %s\n",
                                 r.type, m.name.c_str());
                    std::abort();
            }
        }
    };

    auto apply_list_32 = [&](LoadedModule& m, const std::vector<LoadedModule::RawRela>& list) {
        for (const auto& r : list) {
            auto* slot = reinterpret_cast<uint32_t*>(m.load_bias + r.offset);
            const uint32_t implicit_addend = r.has_explicit_addend ? static_cast<uint32_t>(r.addend) : *slot;
            switch (r.type) {
                case R_ARM_NONE:
                    break;
                case R_ARM_RELATIVE:
                    *slot = static_cast<uint32_t>(m.load_bias) + implicit_addend;
                    break;
                case R_ARM_ABS32: {
                    const auto& sym = m.dynsyms.at(r.sym_idx);
                    bool is_weak = ((sym.info >> 4) == STB_WEAK);
                    uint64_t target = sym.name.empty()
                                          ? (m.load_bias + sym.value)
                                          : ResolveSymbol(sym.name, is_weak, &local_unresolved);
                    if (target >= 0x100000000ULL) {
                        std::fprintf(stderr, "[ELF32 FATAL] Symbol '%s' resolved above 4GB: 0x%llx\n",
                                     sym.name.c_str(), static_cast<unsigned long long>(target));
                        std::abort();
                    }
                    *slot = static_cast<uint32_t>(target) + implicit_addend;
                    break;
                }
                case R_ARM_GLOB_DAT:
                case R_ARM_JUMP_SLOT: {
                    const auto& sym = m.dynsyms.at(r.sym_idx);
                    bool is_weak = ((sym.info >> 4) == STB_WEAK);
                    uint64_t target = sym.name.empty()
                                          ? (m.load_bias + sym.value)
                                          : ResolveSymbol(sym.name, is_weak, &local_unresolved);
                    if (target >= 0x100000000ULL) {
                        std::fprintf(stderr, "[ELF32 FATAL] Symbol '%s' resolved above 4GB: 0x%llx\n",
                                     sym.name.c_str(), static_cast<unsigned long long>(target));
                        std::abort();
                    }
                    *slot = static_cast<uint32_t>(target);
                    break;
                }
                case R_ARM_COPY: {
                    const auto& sym = m.dynsyms.at(r.sym_idx);
                    uint64_t target = ResolveSymbol(sym.name, false, &local_unresolved);
                    if (target && sym.size > 0) {
                        std::memcpy(slot, reinterpret_cast<const void*>(static_cast<uintptr_t>(target)),
                                    static_cast<size_t>(sym.size));
                    }
                    break;
                }
                default:
                    std::fprintf(stderr, "[ELF32 FATAL] Unsupported ARM reloc type %u in %s\n",
                                 r.type, m.name.c_str());
                    std::abort();
            }
        }
    };

    for (auto& m : modules_) {
        if (m.is_elf32) {
            apply_list_32(m, m.rela_dyn);
            apply_list_32(m, m.rela_plt);
        } else {
            apply_list_64(m, m.rela_dyn);
            apply_list_64(m, m.rela_plt);
        }
    }

    if (out_unresolved) {
        *out_unresolved = local_unresolved;
    }
    return local_unresolved.size();
}

void ElfLoader::RunInitArrays() {
    cpu_.EnsureThreadInit();
    for (const auto& m : modules_) {
        if (m.init_func != 0) {
            cpu_.CallGuest(m.init_func);
        }
        for (uint64_t slot_va : m.init_array) {
            uint64_t fn_ptr = m.is_elf32
                                  ? static_cast<uint64_t>(*reinterpret_cast<const uint32_t*>(slot_va))
                                  : *reinterpret_cast<const uint64_t*>(slot_va);
            if (fn_ptr != 0 && fn_ptr != UINT64_MAX && (!m.is_elf32 || fn_ptr != 0xFFFFFFFFULL)) {
                cpu_.CallGuest(fn_ptr);
            }
        }
    }
}

uint64_t ElfLoader::FindExport(const std::string& name) const {
    for (const auto& m : modules_) {
        if (auto it = m.exports.find(name); it != m.exports.end()) {
            return it->second;
        }
    }
    return FindHostSymbol(name);
}

uint64_t ElfLoader::FindHostSymbol(const std::string& name) const {
    if (auto it = host_symbols_.find(name); it != host_symbols_.end()) {
        return it->second;
    }
    return 0;
}

const LoadedModule* ElfLoader::FindModuleByAddress(uint64_t addr) const {
    for (const auto& m : modules_) {
        uint64_t lo = reinterpret_cast<uint64_t>(m.base);
        if (addr >= lo && addr < lo + m.map_size) {
            return &m;
        }
    }
    return nullptr;
}
