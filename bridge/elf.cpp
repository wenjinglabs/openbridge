#include "elf.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <optional>
#include <set>

namespace ob {
namespace {
using View = std::span<const Byte>;
constexpr U64 max_symbols = 16384;
constexpr U64 pt_load = 1, pt_dynamic = 2, pt_interp = 3, pt_tls = 7, pt_relro = 0x6474e552;
constexpr U64 dt_needed = 1, dt_pltrelsz = 2, dt_pltgot = 3, dt_pltrel = 20, dt_jmprel = 23,
              dt_hash = 4, dt_strtab = 5, dt_symtab = 6, dt_rela = 7, dt_relasz = 8,
              dt_relaent = 9, dt_strsz = 10, dt_syment = 11, dt_init = 12, dt_fini = 13, dt_soname = 14,
              dt_init_array = 25, dt_fini_array = 26, dt_init_arraysz = 27, dt_fini_arraysz = 28, dt_flags = 30,
              dt_relrsz = 35, dt_relr = 36, dt_relrent = 37,
              dt_android_rela = 0x60000011, dt_android_relasz = 0x60000012,
              dt_android_relr = 0x6fffe000, dt_android_relrsz = 0x6fffe001, dt_android_relrent = 0x6fffe003,
              dt_gnu_hash = 0x6ffffef5, dt_relacount = 0x6ffffff9, dt_flags1 = 0x6ffffffb,
              dt_versym = 0x6ffffff0, dt_verneed = 0x6ffffffe, dt_verneednum = 0x6fffffff;

void require(bool ok, const char* message) {
    if (!ok) throw ElfError(message);
}

bool fits(U64 offset, U64 size, U64 total) {
    return offset <= total && size <= total - offset;
}

View slice(View data, U64 offset, U64 size) {
    require(fits(offset, size, data.size()), "ELF range outside file or table");
    return data.subspan(offset, size);
}

template<typename T> T read(View data, U64 offset) {
    // Both supported hosts and the accepted ELF format are little-endian.
    T result;
    std::memcpy(&result, slice(data, offset, sizeof(T)).data(), sizeof(T));
    return result;
}

// SLEB128 deltas are decoded as two's-complement bits. No pointer arithmetic
// or signed overflow is allowed to depend on untrusted stream lengths.
class PackedRela {
    View bytes_;
    U64 next() {
        U64 bits = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            require(!bytes_.empty(), "truncated APS2 integer");
            const auto b = bytes_.front();
            bytes_ = bytes_.subspan(1);
            if (shift == 63) require(!b || b == 127, "APS2 integer overflow");
            bits |= U64(b & 127) << shift;
            if (b & 128) continue;
            if ((b & 64) && shift < 63) bits |= ~U64(0) << (shift + 7);
            return bits;
        }
        throw ElfError("APS2 integer overflow");
    }
    static U64 advance(U64 previous, U64 delta) {
        const U64 value = previous + delta;
        require(!(((previous ^ value) & (delta ^ value)) >> 63), "APS2 delta overflow");
        return value;
    }
public:
    explicit PackedRela(View bytes) : bytes_(bytes) {}
    template<class Apply> void decode(Apply& apply) {
        require(bytes_.size() >= 6 && !std::memcmp(bytes_.data(), "APS2", 4), "invalid APS2 header");
        bytes_ = bytes_.subspan(4);
        U64 left = next(), target = next(), addend = 0;
        require(left <= max_symbols && !(target >> 63), "invalid APS2 count or start");
        while (left) {
            const auto size = next(), flags = next();
            require(size && size <= left, "invalid APS2 group length");
            constexpr unsigned info_group = 1, offset_group = 2, addend_group = 4, has_addend = 8;
            require(flags <= 15 && (!(flags & addend_group) || (flags & has_addend)),
                    "invalid APS2 group flags");
            const U64 step = flags & offset_group ? next() : 0;
            const U64 info = flags & info_group ? next() : 0;
            // Bionic applies a shared addend delta once at the group boundary.
            if (!(flags & has_addend)) addend = 0;
            else if (flags & addend_group) addend = advance(addend, next());
            for (U64 i = 0; i < size; ++i) {
                target = advance(target, flags & offset_group ? step : next());
                const auto entry = flags & info_group ? info : next();
                if ((flags & has_addend) && !(flags & addend_group)) addend = advance(addend, next());
                apply(target, entry, addend);
            }
            left -= size;
        }
        // LLD can retain zero padding when the final encoded size shrinks.
        require(std::all_of(bytes_.begin(), bytes_.end(), [](Byte b) { return b == 0; }),
                "trailing APS2 data");
    }
};

template<class Apply> void relr(View bytes, Apply& apply) {
    require(bytes.size() % 8 == 0 && bytes.size() / 8 <= max_symbols, "invalid RELR size");
    U64 cursor = 0, count = 0;
    auto relocate = [&](U64 address) {
        require(++count <= max_symbols, "too many RELR entries");
        apply(address, 1027, std::nullopt);
    };
    for (U64 off = 0; off < bytes.size(); off += 8) {
        const U64 w = read<U64>(bytes, off);
        if (!(w & 1)) {
            require(w <= ~U64(0) - 8, "invalid RELR base");
            relocate(w);
            cursor = w + 8;
            continue;
        }
        require(cursor && cursor <= ~U64(0) - 63 * 8, "invalid RELR bitmap");
        for (U64 mask = w >> 1; mask; mask &= mask - 1)
            relocate(cursor + std::countr_zero(mask) * 8);
        cursor += 63 * 8;
    }
}

struct Header {
    Word flags;
    U64 offset, va, filesz, memsz;
};

struct Layout {
    View file;
    std::vector<Header> loads;

    // Dynamic pointers are virtual addresses. Resolve only file-backed bytes,
    // never metadata from zero-fill or the gap between two PT_LOAD segments.
    View from(U64 va) const {
        for (const auto& seg : loads) {
            if (va >= seg.va && va - seg.va < seg.filesz)
                return slice(file, seg.offset + (va - seg.va), seg.filesz - (va - seg.va));
        }
        throw ElfError("dynamic address is not file-backed");
    }
    View at(U64 va, U64 size) const { return slice(from(va), 0, size); }
};

// GNU hash has no nchain. The last nonempty bucket's chain ends at the final dynsym.
U64 gnu_count(View table) {
    const U64 buckets = read<Word>(table, 0), start = read<Word>(table, 4);
    const U64 bloom = read<Word>(table, 8);
    require(buckets && buckets <= max_symbols && bloom && bloom <= max_symbols &&
            !(bloom & (bloom - 1)) && start && start <= max_symbols, "invalid GNU hash header");
    const U64 off = 16 + bloom * 8;
    auto indices = slice(table, off, buckets * 4);
    U64 last = 0;
    for (U64 i = 0; i < buckets; ++i) {
        const U64 index = read<Word>(indices, i * 4);
        require(!index || (index >= start && index < max_symbols), "invalid GNU hash bucket");
        last = std::max(last, index);
    }
    if (!last) return start;
    const U64 chains = off + buckets * 4;
    for (U64 index = last; index < max_symbols; ++index)
        if (read<Word>(table, chains + (index - start) * 4) & 1) return index + 1;
    throw ElfError("unterminated GNU hash chain");
}

std::string symbol_name(View strings, U64 offset) {
    require(offset < strings.size(), "symbol string out of range");
    const auto name = strings.subspan(offset, std::min<U64>(strings.size() - offset, 513));
    const auto end = std::find(name.begin(), name.end(), 0);
    require(end != name.end() && end != name.begin(), "invalid or long symbol name");
    require(std::all_of(name.begin(), end, [](Byte c) { return c >= 32 && c < 127; }),
            "unsupported symbol name");
    return std::string(name.begin(), end);
}

Word elf_hash(std::string_view name) {
    Word h = 0;
    for (unsigned char c : name) {
        h = (h << 4) + c;
        const Word high = h & 0xf0000000;
        h = (h ^ (high >> 24)) & ~high;
    }
    return h;
}

struct Version { std::string library, name; };
// Accept the forward-linked version requirements emitted by the NDK. Keep
// all offsets in one file-backed segment and bound the combined chain length.
std::map<unsigned, Version> version_needs(View table, U64 count, View strings,
                                         const std::vector<std::string>& needed) {
    using Half = std::uint16_t;
    require(count && count <= needed.size(), "invalid VERNEED count");
    std::map<unsigned, Version> result;
    std::set<std::string> libraries;
    // lld groups all Verneed headers before their Vernaux arrays. Other
    // producers interleave them. Both chains use 16-byte disjoint records.
    std::vector<U64> records;
    U64 offset = 0;
    for (U64 n = 0; n < count; ++n) {
        records.push_back(offset);
        const auto item = slice(table, offset, 16);
        const U64 length = read<Half>(item, 2), first = read<Word>(item, 8), next = read<Word>(item, 12);
        require(read<Half>(item, 0) == 1 && length && length <= max_symbols - result.size() &&
                first >= 16 && !(first & 3) && !(next & 3) &&
                (n + 1 == count ? !next : next >= 16), "invalid VERNEED record");
        const auto library = symbol_name(strings, read<Word>(item, 4));
        require(std::find(needed.begin(), needed.end(), library) != needed.end() &&
                libraries.insert(library).second, "invalid VERNEED library");
        U64 pos = first;
        for (U64 i = 0; i < length; ++i) {
            records.push_back(offset + pos);
            const auto aux = slice(table, offset + pos, 16);
            const unsigned index = read<Half>(aux, 6);
            const U64 step = read<Word>(aux, 12);
            const auto version = symbol_name(strings, read<Word>(aux, 8));
            require(!read<Half>(aux, 4) && index >= 2 && index < 0x8000 &&
                    read<Word>(aux, 0) == elf_hash(version) &&
                    !(step & 3) && (i + 1 == length ? !step : step >= 16) &&
                    result.emplace(index, Version{library, version}).second, "invalid VERNEED auxiliary record");
            pos += step;
        }
        offset += next;
    }
    std::sort(records.begin(), records.end());
    for (std::size_t i = 1; i < records.size(); ++i)
        require(records[i] - records[i-1] >= 16, "overlapping VERNEED records");
    return result;
}
} // namespace

ElfImage::ElfImage(View file) : ElfImage(file, bias) {
    require(needed_.empty() && pending_.empty() && !tls_.size, "library requires LinkedImage");
}

ElfImage::ElfImage(View file, U64 load_bias) : load_bias_(load_bias) {
    require(file.size() >= 64 && file.size() <= limit, "invalid ELF file size");
    require(read<Word>(file, 0) == 0x464c457f && file[4] == 2 && file[5] == 1 && file[6] == 1 &&
            read<Word>(file, 20) == 1, "expected little-endian ELF64");
    require(read<std::uint16_t>(file, 16) == 3 && read<std::uint16_t>(file, 18) == 183,
            "expected AArch64 ET_DYN");
    require(read<std::uint16_t>(file, 52) == 64 && read<std::uint16_t>(file, 54) == 56,
            "invalid ELF header size");
    const auto n = read<std::uint16_t>(file, 56);
    require(n && n <= 128, "invalid program header count");
    const auto phdrs = slice(file, read<U64>(file, 32), n * 56);
    Layout layout{file, {}};
    std::optional<Header> dynamic, relro, tls;
    U64 last_end = 0;
    for (unsigned i = 0; i < n; ++i) {
        auto ph = phdrs.subspan(i * 56, 56);
        const auto type = read<Word>(ph, 0);
        const Header h{read<Word>(ph, 4), read<U64>(ph, 8), read<U64>(ph, 16),
                       read<U64>(ph, 32), read<U64>(ph, 40)};
        require(type != pt_interp, "interpreter unsupported");
        if (type != pt_load && type != pt_dynamic && type != pt_relro && type != pt_tls) continue;
        require(fits(h.offset, h.filesz, file.size()) && h.filesz <= h.memsz &&
                fits(h.va, h.memsz, limit), "invalid segment bounds");
        if (type == pt_tls) {
            require(!tls, "duplicate PT_TLS");
            const U64 align = std::max<U64>(1, read<U64>(ph, 48));
            require(h.flags == 4 && h.memsz && h.memsz <= 65536 && align <= 65536 &&
                    !(align & (align - 1)) && h.va % align == h.offset % align, "invalid PT_TLS layout");
            tls = h;
            tls_.init_address = load_bias_ + h.va;
            tls_.file_size = h.filesz;
            tls_.size = h.memsz;
            tls_.alignment = align;
        } else if (type == pt_dynamic) {
            require(!dynamic, "duplicate PT_DYNAMIC");
            dynamic = h;
        } else if (type == pt_relro) {
            require(!relro, "duplicate RELRO");
            relro = h;
        } else if (h.memsz) {
            const auto align = read<U64>(ph, 48);
            require(align <= bias && (!align || (!(align & (align - 1)) && h.va % align == h.offset % align)),
                    "invalid PT_LOAD alignment");
            require(h.va >= last_end, "overlapping or unsorted segments");
            require(h.flags == 4 || h.flags == 5 || h.flags == 6, "unsupported PT_LOAD permissions");
            last_end = h.va + h.memsz;
            layout.loads.push_back(h);
            Region region{load_bias_ + h.va, bool(h.flags & 2), std::vector<Byte>(h.memsz)};
            std::memcpy(region.bytes.data(), file.data() + h.offset, h.filesz);
            if (h.flags & 1) {
                require(!text_bytes_ && h.filesz && h.memsz == h.filesz && !(h.va & 3) &&
                        !(h.filesz & 3), "unsupported executable segment");
                text_address_ = region.base;
                text_bytes_ = h.filesz;
            }
            segments_.push_back(std::move(region));
        }
    }
    require(text_bytes_ && dynamic && dynamic->filesz && dynamic->filesz % 16 == 0 &&
            dynamic->filesz <= 4096, "missing text or invalid dynamic table");
    // Only .tdata needs file backing. The .tbss range can overlap non-TLS
    // metadata in a DSO, and a pure .tbss need not be in a PT_LOAD at all.
    if (tls && tls->filesz)
        require(std::any_of(layout.loads.begin(), layout.loads.end(), [&](const Header& h) {
            return !(h.flags & 1) && fits(tls->va - h.va, tls->filesz, h.filesz) &&
                   h.offset + (tls->va - h.va) == tls->offset;
        }), "inconsistent PT_TLS mapping");
    const auto table = layout.at(dynamic->va, dynamic->filesz);
    require(table.data() == file.data() + dynamic->offset, "inconsistent PT_DYNAMIC mapping");
    std::map<U64, U64> tags;
    std::vector<U64> needed_offsets;
    bool terminated = false;
    for (U64 i = 0; i < table.size(); i += 16) {
        U64 tag = read<U64>(table, i), value = read<U64>(table, i + 8);
        if (!tag) { terminated = true; break; }
        switch (tag) {
            case dt_hash: case dt_strtab: case dt_symtab: case dt_rela: case dt_relasz:
            case dt_relaent: case dt_strsz: case dt_syment: case dt_soname:
            case dt_init: case dt_init_array: case dt_init_arraysz:
            case dt_fini: case dt_fini_array: case dt_fini_arraysz:
            case dt_versym: case dt_verneed: case dt_verneednum:
            case dt_android_rela: case dt_android_relasz:
            case dt_relr: case dt_relrsz: case dt_relrent:
            case dt_android_relr: case dt_android_relrsz: case dt_android_relrent:
            case dt_gnu_hash: case dt_relacount: break;
            case dt_flags: require(!(value & ~U64(8 | 16)), "unsupported ELF flags"); break;
            case dt_flags1: require(!(value & ~U64(1)), "unsupported ELF flags1"); break;
            case dt_needed: needed_offsets.push_back(value); continue;
            case dt_pltrelsz: case dt_pltgot: case dt_pltrel: case dt_jmprel: break;
            default: throw ElfError("unsupported dynamic tag");
        }
        require(tags.emplace(tag, value).second, "duplicate dynamic tag");
    }
    require(terminated, "missing DT_NULL");
    auto get = [&](U64 tag) {
        require(tags.contains(tag), "missing dynamic tag");
        return tags.at(tag);
    };
    require(get(dt_syment) == 24, "invalid DT_SYMENT");
    auto hooks = [&](U64 single, U64 array, U64 length) {
        Hooks result;
        const bool fini = single == dt_fini;
        if (tags.contains(single)) {
            const auto va = get(single);
            require(!(va & 3) && fits(va - (text_address_ - load_bias_), 4, text_bytes_),
                    fini ? "DT_FINI outside aligned text" : "DT_INIT outside aligned text");
            result.single = load_bias_ + va;
        }
        if (tags.contains(array) || tags.contains(length)) {
            const auto va = get(array);
            result.size = get(length);
            require(!(va & 7) && !(result.size & 7) && result.size <= 256 * 8,
                    fini ? "invalid DT_FINI_ARRAY layout" : "invalid DT_INIT_ARRAY layout");
            if (result.size) {
                require(std::any_of(layout.loads.begin(), layout.loads.end(), [&](const Header& h) {
                    return !(h.flags & 1) && fits(va - h.va, result.size, h.filesz);
                }), fini ? "DT_FINI_ARRAY outside file-backed data" : "DT_INIT_ARRAY outside file-backed data");
                result.array = load_bias_ + va;
            }
        }
        return result;
    };
    init_ = hooks(dt_init, dt_init_array, dt_init_arraysz);
    fini_ = hooks(dt_fini, dt_fini_array, dt_fini_arraysz);
    auto strings = layout.at(get(dt_strtab), get(dt_strsz));
    require(!strings.empty() && strings.front() == 0 && strings.back() == 0, "invalid string table");
    if (tags.contains(dt_soname)) soname_ = symbol_name(strings, get(dt_soname));
    for (auto off : needed_offsets) {
        auto name = symbol_name(strings, off);
        require(std::find(needed_.begin(), needed_.end(), name) == needed_.end(), "duplicate DT_NEEDED");
        needed_.push_back(std::move(name));
    }
    U64 count = 0;
    if (tags.contains(dt_hash)) {
        auto hash = layout.from(get(dt_hash));
        const U64 buckets = read<Word>(hash, 0);
        count = read<Word>(hash, 4);
        require(buckets && buckets <= max_symbols && count && count <= max_symbols &&
                fits(8, (buckets + count) * 4, hash.size()), "invalid SysV hash table");
    }
    if (tags.contains(dt_gnu_hash)) {
        const auto size = gnu_count(layout.from(get(dt_gnu_hash)));
        require(!count || count == size, "inconsistent symbol count");
        count = size;
    }
    require(count, "missing dynamic hash table");
    View versions;
    std::map<unsigned, Version> requirements;
    if (tags.contains(dt_versym) || tags.contains(dt_verneed) || tags.contains(dt_verneednum)) {
        require(!(get(dt_versym) & 1) && !(get(dt_verneed) & 3), "unaligned version metadata");
        versions = layout.at(get(dt_versym), count * 2);
        require(!read<std::uint16_t>(versions, 0), "invalid local symbol version");
        requirements = version_needs(layout.from(get(dt_verneed)), get(dt_verneednum), strings, needed_);
    }
    auto symbols = layout.at(get(dt_symtab), count * 24);
    symbols_.resize(count);
    std::set<std::string> names;
    for (U64 i = 1; i < count; ++i) {
        auto sym = symbols.subspan(i * 24, 24);
        const auto section = read<std::uint16_t>(sym, 6);
        const unsigned binding = sym[4] >> 4, visibility = sym[5] & 3, type = sym[4] & 15;
        const bool supported = (type == 1 || type == 2 || type == stt_tls) && (binding == 1 || binding == 2) &&
                               (visibility == 0 || visibility == 3);
        const unsigned version = versions.empty() ? 1 : read<std::uint16_t>(versions, i * 2);
        const bool weak = !section && binding == 2 && type == 0 && version == 1 &&
                          !read<U64>(sym, 8) && !read<U64>(sym, 16);
        require(section || (((supported && binding == 1) || weak) && visibility == 0 && !needed_.empty()),
                "unsupported undefined symbol");
        require(version == 1 || (version >= 2 && !section && requirements.contains(version)),
                "unsupported or unknown symbol version");
        if (!supported && !weak) continue;
        auto name = symbol_name(strings, read<Word>(sym, 0));
        require(names.insert(name).second, "duplicate dynamic symbol");
        symbols_[i] = {name, type, section != 0, {}, {}, weak};
        if (version != 1) {
            const auto& required = requirements.at(version);
            symbols_[i].library = required.library;
            symbols_[i].version = required.name;
        }
        if (!section) continue;
        const U64 va = read<U64>(sym, 8), size = read<U64>(sym, 16);
        require(section < 0xff00 && size, "invalid symbol definition");
        if (type == stt_tls) {
            require(fits(va, size, tls_.size), "symbol outside PT_TLS");
            tls_.variables.emplace(name, Tls::Variable{va, size});
        } else if (type == 2) {
            require(!(size & 3) && !(va & 3) &&
                    fits(va - (text_address_ - load_bias_), size, text_bytes_), "symbol outside text");
            exports_.emplace(name, Symbol{load_bias_ + va, size});
        } else {
            require(std::any_of(layout.loads.begin(), layout.loads.end(), [&](const Header& h) {
                return !(h.flags & 1) && fits(va - h.va, size, h.memsz);
            }), "object outside data");
            objects_.emplace(name, Symbol{load_bias_ + va, size});
        }
    }

    // All three formats patch the same set of guest slots. A TLSDESC
    // occupies two slots, even when another table only names its second word.
    std::set<U64> seen;
    auto apply = [&](U64 target, U64 info, std::optional<U64> explicit_addend,
                     bool plt = false, bool relative_prefix = false) {
        const Word kind = Word(info), index = Word(info >> 32);
        const bool tls_reloc = kind == r_tls_tprel || kind == r_tlsdesc;
        require(plt ? kind == 1026 : (kind == 1027 || kind == 257 || kind == 1025 || tls_reloc),
                "unsupported AArch64 relocation");
        require(!relative_prefix || kind == 1027, "invalid RELACOUNT prefix");
        require(!(target & 7) && seen.insert(target).second, "invalid relocation offset");
        const U64 slot_size = kind == r_tlsdesc ? 16 : 8;
        if (slot_size == 16) require(seen.insert(target + 8).second, "overlapping TLS descriptor");
        Byte* destination = nullptr;
        for (auto& region : segments_) {
            const U64 va = region.base - load_bias_;
            if (region.writable && fits(target - va, slot_size, region.bytes.size())) {
                destination = region.bytes.data() + (target - va);
                break;
            }
        }
        require(destination, "relocation outside writable segment");
        U64 addend;
        if (explicit_addend) addend = *explicit_addend;
        else std::memcpy(&addend, destination, sizeof(addend)); // RELR uses the target's original contents
        if (tls_reloc) {
            require(index ? index < symbols_.size() && symbols_[index].type == stt_tls :
                            addend < tls_.size, "invalid TLS relocation");
            pending_.push_back({load_bias_ + target, index, kind, addend});
        } else if (kind == 1027) {
            const bool mapped = std::any_of(segments_.begin(), segments_.end(), [&](const auto& region) {
                return addend - (region.base - load_bias_) < region.bytes.size();
            });
            require(!index && mapped, "invalid relative relocation");
            const U64 pointer = load_bias_ + addend;
            std::memcpy(destination, &pointer, sizeof(pointer));
        } else {
            require(!addend && index && index < symbols_.size() &&
                    (symbols_[index].type || (kind == 1025 && symbols_[index].weak_untyped)) &&
                    symbols_[index].type != stt_tls && (!plt || symbols_[index].type == 2),
                    "invalid symbolic relocation");
            pending_.push_back({load_bias_ + target, index, kind});
        }
        ++relocations_;
    };
    auto relocations = [&](U64 va_table, U64 length, bool plt, U64 relative_count) {
        require(length % 24 == 0 && length / 24 <= max_symbols && relative_count <= length / 24,
                "invalid RELA size");
        const auto rela = layout.at(va_table, length);
        for (U64 off = 0; off < length; off += 24)
            apply(read<U64>(rela, off), read<U64>(rela, off + 8), read<U64>(rela, off + 16),
                  plt, off / 24 < relative_count);
    };

    // Android's pre-standard and System V tags describe the same RELR data.
    const bool standard = tags.contains(dt_relr) || tags.contains(dt_relrsz) || tags.contains(dt_relrent);
    const bool android = tags.contains(dt_android_relr) || tags.contains(dt_android_relrsz) ||
                         tags.contains(dt_android_relrent);
    if (standard || android) {
        require(!(standard && android), "mixed RELR tag families");
        require(get(standard ? dt_relrent : dt_android_relrent) == 8, "invalid RELR entry size");
        const auto address = get(standard ? dt_relr : dt_android_relr);
        require(!(address & 7), "unaligned RELR table");
        relr(layout.at(address, get(standard ? dt_relrsz : dt_android_relrsz)), apply);
    }
    const bool packed = tags.contains(dt_android_rela) || tags.contains(dt_android_relasz);
    if (packed) {
        if (tags.contains(dt_relaent)) require(get(dt_relaent) == 24, "invalid packed RELA entry size");
        PackedRela(layout.at(get(dt_android_rela), get(dt_android_relasz))).decode(apply);
    }
    if (tags.contains(dt_rela) || tags.contains(dt_relasz) || (!packed && tags.contains(dt_relaent)) ||
        tags.contains(dt_relacount)) {
        require(get(dt_relaent) == 24, "invalid RELA entry size");
        relocations(get(dt_rela), get(dt_relasz), false, tags.contains(dt_relacount) ? get(dt_relacount) : 0);
    }
    if (tags.contains(dt_jmprel) || tags.contains(dt_pltrel) || tags.contains(dt_pltrelsz)) {
        require(get(dt_pltrel) == dt_rela, "PLT requires RELA");
        const auto got = get(dt_pltgot);
        require(!(got & 7) && std::any_of(layout.loads.begin(), layout.loads.end(), [&](const Header& h) {
            return (h.flags & 2) && fits(got - h.va, 8, h.memsz);
        }), "invalid PLT GOT");
        relocations(get(dt_jmprel), get(dt_pltrelsz), true, 0);
    }
    if (relro && relro->memsz) {
        bool covered = false;
        for (auto& region : segments_) {
            const U64 start = load_bias_ + relro->va;
            if (region.writable && fits(start - region.base, relro->memsz, region.bytes.size())) {
                region.relro_start = start;
                region.relro_end = start + relro->memsz;
                covered = true;
            }
        }
        require(covered, "invalid RELRO range");
    }
    for (auto& region : segments_) {
        if (!region.writable) {
            const auto owner = std::make_shared<const std::vector<Byte>>(std::move(region.bytes));
            region.share(owner, *owner);
            if (region.base == text_address_) text_ = owner;
        }
    }
}

std::vector<Word> ElfImage::text() const {
    std::vector<Word> result(text_bytes_ / sizeof(Word));
    std::memcpy(result.data(), text_->data(), text_bytes_);
    return result;
}

void ElfImage::initialize(Machine& machine, std::string_view name) const {
    require(needed_.empty(), "use LinkedImage to initialize dependencies");
    require(!machine.pending_fini, "close the current session before replacing it");
    require(!init_.single && !init_.size && !fini_.single && !fini_.size,
            "use LinkedImage to run library hooks");
    const auto it = exports_.find(name);
    require(it != exports_.end(), "exported function not found");
    machine.regions = segments_;
    machine.heap = {};
    machine.finalizers.clear();
    machine.tp = 0;
    machine.image_id = 0;
    machine.pc = it->second.address;
}
} // namespace ob
