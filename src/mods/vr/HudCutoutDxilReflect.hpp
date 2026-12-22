#pragma once

// HUD character cut-outs: recognises TEKKEN 8's Slate "flag" pixel shaders by what they declare instead of by their
// bytecode hash, so a game patch that recompiles them keeps working.
//
// A flag pixel shader cuts the HUD where the custom stencil is set, for the elements the game marks with a per-draw
// word in $Globals. The rule, read from the shader's own reflection (the DXIL container's STAT part, or the DXIL part
// when that still carries the names):
//  - the cbuffer at b0 space 0 is a struct with a field `bEnableCustomStencil` of type uint; its byte offset is the flag
//    offset (116, or 68 in 3 of the demo's 106 shaders);
//  - an SRV whose name ends in `CustomStencilTexture` with uint (U32) elements is declared (DXIL keeps only the
//    resources a shader uses).
// Anything else, including a container or bitcode this reader cannot follow, is "not a flag shader": the caller then
// treats the pipeline as an ordinary one (no cut from it; if no flag draw is seen for 10 s the cut-outs are hidden).
//
// The reader is a small LLVM 3.7 bitstream reader (DXIL's bitcode format): it walks the module's type table, module
// constants and module metadata, and skips function bodies by their block length. Every read is bounds-checked; a
// malformed input ends the walk with a reject. Header only (no CMake entry needed).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace hud_cutout_dxil {
enum class Verdict : uint8_t {
    flag,              // a flag pixel shader: `offset` is valid
    not_dxil,          // no DXIL container (e.g. DXBC from fxc), or no STAT / DXIL part
    malformed,         // the container or bitcode could not be read
    no_globals,        // no cbuffer at b0 space 0 (or its struct type unknown)
    no_field,          // no field named bEnableCustomStencil in it (or reflection names stripped)
    field_not_uint,    // the field is there but not a uint
    bad_offset,        // its offset is not 4-aligned or not inside the cbuffer
    no_stencil_srv,    // no u32 SRV named *CustomStencilTexture
};

inline const char* to_string(Verdict v) {
    switch (v) {
    case Verdict::flag: return "flag pixel shader";
    case Verdict::not_dxil: return "not a DXIL container";
    case Verdict::malformed: return "container or bitcode not readable";
    case Verdict::no_globals: return "no cbuffer at b0 space 0";
    case Verdict::no_field: return "no bEnableCustomStencil field in it";
    case Verdict::field_not_uint: return "bEnableCustomStencil is not a uint";
    case Verdict::bad_offset: return "bEnableCustomStencil offset outside the cbuffer";
    case Verdict::no_stencil_srv: return "no uint *CustomStencilTexture SRV";
    }
    return "?";
}

struct Result {
    Verdict verdict{Verdict::malformed};
    uint32_t offset{};  // byte offset of bEnableCustomStencil in the b0 cbuffer (verdict flag only)
    bool from_stat{};   // read from the STAT part (else the DXIL part)
};

namespace detail {
constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) | ((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
}

inline uint32_t rd32(const uint8_t* p) {
    uint32_t v{};
    std::memcpy(&v, p, 4);
    return v;
}

class Bits {
public:
    Bits(const uint8_t* p, size_t bytes) : m_p{p}, m_nbits{bytes * 8} {}

    bool bad() const { return m_bad; }
    void fail() { m_bad = true; m_pos = m_nbits; }
    size_t pos() const { return m_pos; }
    size_t left() const { return m_nbits - m_pos; }
    bool at_end() const { return m_pos >= m_nbits; }

    void seek(size_t bit) {
        if (bit > m_nbits) {
            fail();
        } else {
            m_pos = bit;
        }
    }

    uint64_t fixed(unsigned n) {
        if (n == 0) {
            return 0;
        }

        if (n > 64 || left() < n) {
            fail();
            return 0;
        }

        // fast path: one unaligned 8-byte load covers any field up to 56 bits away from the end
        if (n <= 56 && (m_pos >> 3) + 8 <= m_nbits / 8) {
            uint64_t w{};
            std::memcpy(&w, m_p + (m_pos >> 3), 8);
            const auto v = (w >> (m_pos & 7)) & ((1ull << n) - 1);
            m_pos += n;
            return v;
        }

        uint64_t v = 0;
        unsigned shift = 0;

        while (n > 0) {
            const unsigned bit = (unsigned)(m_pos & 7);
            const unsigned take = (std::min)(8u - bit, n);
            const uint64_t chunk = (uint64_t)(m_p[m_pos >> 3] >> bit) & ((1u << take) - 1u);
            v |= chunk << shift;
            shift += take;
            m_pos += take;
            n -= take;
        }

        return v;
    }

    uint64_t vbr(unsigned n) {
        if (n < 2 || n > 32) {
            fail();
            return 0;
        }

        const uint64_t hi = 1ull << (n - 1);
        uint64_t v = 0;
        unsigned shift = 0;

        for (;;) {
            const auto chunk = fixed(n);

            if (m_bad) {
                return 0;
            }

            if (shift < 64) {
                v |= (chunk & (hi - 1)) << shift;
            } else if ((chunk & (hi - 1)) != 0) {
                fail();  // more than 64 bits of value
                return 0;
            }

            if ((chunk & hi) == 0) {
                return v;
            }

            shift += n - 1;

            if (shift > 70) {
                fail();
                return 0;
            }
        }
    }

    void align32() { seek((m_pos + 31) & ~(size_t)31); }

private:
    const uint8_t* m_p;
    size_t m_nbits;
    size_t m_pos{};
    bool m_bad{};
};

struct AbbrevOp {
    enum Kind : uint8_t { literal, fixed, vbr, array, char6, blob } kind{};
    uint64_t value{};
};
using Abbrev = std::vector<AbbrevOp>;

// LLVM 3.7 block / record ids used here
constexpr uint64_t BLOCKINFO = 0, MODULE = 8, CONSTANTS = 11, METADATA = 15, TYPES = 17;

struct Type {
    uint8_t code{};      // TYPE_CODE_*
    uint64_t pointee{};  // POINTER only
};

struct Value {
    enum Kind : uint8_t { other, integer } kind{};
    int64_t i{};
};

struct Md {
    enum Kind : uint8_t { k_other, k_string, k_value, k_node } kind{};
    std::string s{};              // string
    uint64_t type{}, value{};     // value: type id, value id
    std::vector<uint64_t> ops{};  // node: md id + 1 (0 = null)
};

class Module {
public:
    bool read(const uint8_t* bc, size_t size) {
        if (size < 8) {
            return false;
        }

        // optional bitcode wrapper header
        if (rd32(bc) == 0x0B17C0DE) {
            if (size < 20) {
                return false;
            }

            const auto off = rd32(bc + 8), len = rd32(bc + 12);

            if (off > size || len > size - off || len < 8) {
                return false;
            }

            bc += off;
            size = len;
        }

        if (bc[0] != 'B' || bc[1] != 'C' || bc[2] != 0xC0 || bc[3] != 0xDE) {
            return false;
        }

        Bits b{bc, size};
        b.seek(32);
        std::vector<Abbrev> none{};

        // top level: abbrev width 2; only ENTER_SUBBLOCK is expected
        while (!b.bad() && b.left() >= 32) {
            const auto id = b.fixed(2);

            if (id != 1) {
                if (id == 0 || b.bad()) {
                    break;  // trailing padding
                }

                return false;
            }

            if (!block(b, 0, none)) {
                return false;
            }
        }

        return !b.bad() && m_module_seen;
    }

    std::vector<Type> types{};
    std::vector<Value> values{};
    std::vector<Md> md{};
    std::unordered_map<std::string, std::vector<uint64_t>> named{};  // named metadata: md ids (0-based)

private:
    // after an ENTER_SUBBLOCK abbrev id: reads the block header and its body (or skips it)
    bool block(Bits& b, int depth, const std::vector<Abbrev>&) {
        const auto id = b.vbr(8);
        const auto width = (unsigned)b.vbr(4);
        b.align32();
        const auto words = b.fixed(32);

        if (b.bad() || words > b.left() / 32) {
            return false;
        }

        const auto end = b.pos() + (size_t)words * 32;
        const bool wanted = id == BLOCKINFO || (depth == 0 && id == MODULE) ||
                            (depth == 1 && (id == TYPES || id == CONSTANTS || id == METADATA));

        if (wanted) {
            if (width < 1 || width > 32 || depth > 2) {
                return false;
            }

            if (id == MODULE) {
                m_module_seen = true;
            }

            if (!body(b, id, width, depth + 1, end)) {
                return false;
            }
        }

        b.seek(end);  // skipped blocks (function bodies, symbol tables...) and any slack
        return !b.bad();
    }

    bool define_abbrev(Bits& b, Abbrev& a) {
        const auto n = b.vbr(5);

        if (b.bad() || n == 0 || n > 64) {
            return false;
        }

        for (uint64_t i = 0; i < n; ++i) {
            AbbrevOp op{};

            if (b.fixed(1) != 0) {
                op.kind = AbbrevOp::literal;
                op.value = b.vbr(8);
            } else {
                switch (b.fixed(3)) {
                case 1: op.kind = AbbrevOp::fixed; op.value = b.vbr(5); break;
                case 2: op.kind = AbbrevOp::vbr; op.value = b.vbr(5); break;
                case 3: op.kind = AbbrevOp::array; break;
                case 4: op.kind = AbbrevOp::char6; break;
                case 5: op.kind = AbbrevOp::blob; break;
                default: return false;
                }

                if ((op.kind == AbbrevOp::fixed && op.value > 64) || (op.kind == AbbrevOp::vbr && op.value > 32)) {
                    return false;
                }

                if ((op.kind == AbbrevOp::fixed || op.kind == AbbrevOp::vbr) && op.value == 0) {
                    op = AbbrevOp{AbbrevOp::literal, 0};  // as LLVM: a zero-width field reads as literal 0
                }

                if (op.kind == AbbrevOp::vbr && op.value == 1) {
                    return false;
                }
            }

            if (b.bad()) {
                return false;
            }

            a.push_back(op);
        }

        return true;
    }

    static bool scalar(Bits& b, const AbbrevOp& op, uint64_t& v) {
        switch (op.kind) {
        case AbbrevOp::literal: v = op.value; return true;
        case AbbrevOp::fixed: v = b.fixed((unsigned)op.value); return !b.bad();
        case AbbrevOp::vbr: v = b.vbr((unsigned)op.value); return !b.bad();
        case AbbrevOp::char6: {
            const auto c = b.fixed(6);
            v = c < 26 ? 'a' + c : c < 52 ? 'A' + (c - 26) : c < 62 ? '0' + (c - 52) : c == 62 ? '.' : '_';
            return !b.bad();
        }
        default: return false;
        }
    }

    bool abbreviated(Bits& b, const Abbrev& a, uint64_t& code, std::vector<uint64_t>& ops) {
        if (a.empty() || !scalar(b, a[0], code)) {
            return false;
        }

        for (size_t i = 1; i < a.size(); ++i) {
            const auto& op = a[i];

            if (op.kind == AbbrevOp::array) {
                if (i + 2 != a.size()) {
                    return false;  // the element type must be the last op
                }

                const auto& elt = a[i + 1];

                if (elt.kind == AbbrevOp::array || elt.kind == AbbrevOp::blob || elt.kind == AbbrevOp::literal) {
                    return false;
                }

                const auto n = b.vbr(6);

                if (b.bad() || n > b.left()) {
                    return false;
                }

                for (uint64_t k = 0; k < n; ++k) {
                    uint64_t v{};

                    if (!scalar(b, elt, v)) {
                        return false;
                    }

                    ops.push_back(v);
                }

                return true;
            }

            if (op.kind == AbbrevOp::blob) {
                if (i + 1 != a.size()) {
                    return false;
                }

                const auto n = b.vbr(6);
                b.align32();

                if (b.bad() || n > b.left() / 8) {
                    return false;
                }

                for (uint64_t k = 0; k < n; ++k) {
                    ops.push_back(b.fixed(8));
                }

                b.align32();
                return !b.bad();
            }

            uint64_t v{};

            if (!scalar(b, op, v)) {
                return false;
            }

            ops.push_back(v);
        }

        return true;
    }

    bool body(Bits& b, uint64_t block_id, unsigned width, int depth, size_t end) {
        std::vector<Abbrev> abbrevs{};

        if (const auto it = m_blockinfo.find(block_id); it != m_blockinfo.end()) {
            abbrevs = it->second;
        }

        uint64_t setbid = UINT64_MAX;  // BLOCKINFO's current target block
        uint64_t cur_type = UINT64_MAX;  // CONSTANTS' SETTYPE
        std::string pending_name{};      // METADATA_NAME before a NAMED_NODE
        std::vector<uint64_t> ops{};

        while (!b.bad() && b.pos() < end) {
            const auto id = b.fixed(width);

            if (b.bad()) {
                return false;
            }

            if (id == 0) {  // END_BLOCK
                b.align32();
                return !b.bad();
            }

            if (id == 1) {  // ENTER_SUBBLOCK
                if (!block(b, depth, abbrevs)) {
                    return false;
                }

                continue;
            }

            if (id == 2) {  // DEFINE_ABBREV
                Abbrev a{};

                if (!define_abbrev(b, a)) {
                    return false;
                }

                if (block_id == BLOCKINFO) {
                    if (setbid == UINT64_MAX || m_blockinfo[setbid].size() > 4096) {
                        return false;
                    }

                    m_blockinfo[setbid].push_back(std::move(a));
                } else {
                    if (abbrevs.size() > 4096) {
                        return false;
                    }

                    abbrevs.push_back(std::move(a));
                }

                continue;
            }

            uint64_t code{};
            ops.clear();

            if (id == 3) {  // UNABBREV_RECORD
                code = b.vbr(6);
                const auto n = b.vbr(6);

                if (b.bad() || n > b.left()) {
                    return false;
                }

                for (uint64_t k = 0; k < n; ++k) {
                    ops.push_back(b.vbr(6));
                }

                if (b.bad()) {
                    return false;
                }
            } else {
                if (id - 4 >= abbrevs.size() || !abbreviated(b, abbrevs[(size_t)(id - 4)], code, ops)) {
                    return false;
                }
            }

            if (++m_records > 2'000'000) {
                return false;
            }

            switch (block_id) {
            case BLOCKINFO:
                if (code == 1) {  // SETBID
                    if (ops.empty()) {
                        return false;
                    }

                    setbid = ops[0];
                }
                break;
            case MODULE:
                // GLOBALVAR, FUNCTION, ALIAS_OLD, ALIAS: module values before the module constants
                if (code == 7 || code == 8 || code == 9 || code == 14) {
                    values.push_back({});
                }
                break;
            case TYPES:
                if (code == 1 || code == 19) {
                    break;  // NUMENTRY, STRUCT_NAME: no type id
                }

                types.push_back({(uint8_t)code, code == 8 && !ops.empty() ? ops[0] : 0});
                break;
            case CONSTANTS:
                if (code == 1) {  // SETTYPE
                    if (ops.empty()) {
                        return false;
                    }

                    cur_type = ops[0];
                } else if (code == 4 && !ops.empty()) {  // INTEGER: sign-rotated VBR
                    const auto v = ops[0];
                    values.push_back({Value::integer, (v & 1) != 0 ? -(int64_t)(v >> 1) : (int64_t)(v >> 1)});
                } else if (code == 2) {  // NULL
                    values.push_back({Value::integer, 0});
                } else {
                    values.push_back({});
                }
                (void)cur_type;
                break;
            case METADATA:
                switch (code) {
                case 1: {  // STRING
                    Md m{Md::k_string};
                    m.s.reserve(ops.size());

                    for (const auto c : ops) {
                        m.s.push_back((char)(uint8_t)c);
                    }

                    md.push_back(std::move(m));
                    break;
                }
                case 2: {  // VALUE: [ty, val]
                    if (ops.size() < 2) {
                        return false;
                    }

                    Md m{Md::k_value};
                    m.type = ops[0];
                    m.value = ops[1];
                    md.push_back(std::move(m));
                    break;
                }
                case 3: case 5: {  // NODE, DISTINCT_NODE: [n x md id + 1]
                    Md m{Md::k_node};
                    m.ops = ops;
                    md.push_back(std::move(m));
                    break;
                }
                case 4:  // NAME
                    pending_name.clear();

                    for (const auto c : ops) {
                        pending_name.push_back((char)(uint8_t)c);
                    }

                    break;
                case 10:  // NAMED_NODE: [n x md id]
                    named[pending_name] = ops;
                    pending_name.clear();
                    break;
                case 6:  // KIND: no id
                    break;
                default:
                    md.push_back({});  // locations, debug info: one id each
                    break;
                }
                break;
            default:
                break;
            }
        }

        return false;  // ran past the block's end without END_BLOCK
    }

    std::unordered_map<uint64_t, std::vector<Abbrev>> m_blockinfo{};
    bool m_module_seen{};
    uint64_t m_records{};
};

// ---- reading the rule out of the module ----
class Rule {
public:
    explicit Rule(const Module& m) : m{m} {}

    Result run() const {
        const auto res_it = m.named.find("dx.resources");

        if (res_it == m.named.end() || res_it->second.size() != 1) {
            return {Verdict::no_globals};
        }

        const auto* lists = node(res_it->second[0]);

        if (lists == nullptr || lists->ops.size() < 3) {
            return {Verdict::no_globals};
        }

        // CBVs: the one at b0 space 0
        const auto* cbvs = node_or_null(lists->ops[2]);
        uint64_t globals_type = UINT64_MAX;
        int64_t globals_size = -1;

        for (size_t i = 0; cbvs != nullptr && i < cbvs->ops.size(); ++i) {
            const auto* c = node_or_null(cbvs->ops[i]);
            int64_t space{}, lower{}, cb_size{};

            if (c == nullptr || c->ops.size() < 7 || !integer(c->ops[3], space) || !integer(c->ops[4], lower) ||
                !integer(c->ops[6], cb_size) || space != 0 || lower != 0) {
                continue;
            }

            const auto* sym = at(c->ops[1]);

            if (sym == nullptr || sym->kind != Md::k_value || sym->type >= m.types.size()) {
                return {Verdict::no_globals};
            }

            globals_type = sym->type;

            if (m.types[(size_t)globals_type].code == 8) {  // POINTER -> the struct
                globals_type = m.types[(size_t)globals_type].pointee;
            }

            globals_size = cb_size;
            break;
        }

        if (globals_type == UINT64_MAX || globals_type >= m.types.size()) {
            return {Verdict::no_globals};
        }

        // the struct annotation of that type: dx.typeAnnotations entries {i32 0, (undef T, !annotation)...}
        Verdict field_verdict = Verdict::no_field;
        int64_t offset = -1;
        const auto ann_it = m.named.find("dx.typeAnnotations");

        for (size_t e = 0; ann_it != m.named.end() && e < ann_it->second.size() && offset < 0; ++e) {
            const auto* entry = node(ann_it->second[e]);
            int64_t tag{};

            if (entry == nullptr || entry->ops.empty() || !integer(entry->ops[0], tag) || tag != 0) {
                continue;
            }

            for (size_t k = 1; k + 1 < entry->ops.size(); k += 2) {
                const auto* t = at(entry->ops[k]);

                if (t == nullptr || t->kind != Md::k_value || t->type != globals_type) {
                    continue;
                }

                const auto* st = node_or_null(entry->ops[k + 1]);

                // {i32 size, !field...}; field: tag / value pairs (6 name, 3 cbuffer offset, 7 component type)
                for (size_t f = 1; st != nullptr && f < st->ops.size(); ++f) {
                    const auto* field = node_or_null(st->ops[f]);
                    bool named_flag = false;
                    int64_t foff = -1, ctype = -1;

                    for (size_t q = 0; field != nullptr && q + 1 < field->ops.size(); q += 2) {
                        int64_t ftag{};

                        if (!integer(field->ops[q], ftag)) {
                            break;
                        }

                        if (ftag == 6) {
                            const auto* s = at(field->ops[q + 1]);
                            named_flag = s != nullptr && s->kind == Md::k_string && s->s == "bEnableCustomStencil";
                        } else if (ftag == 3) {
                            integer(field->ops[q + 1], foff);
                        } else if (ftag == 7) {
                            integer(field->ops[q + 1], ctype);
                        }
                    }

                    if (!named_flag) {
                        continue;
                    }

                    if (ctype != 5) {  // DXIL CompType U32
                        field_verdict = Verdict::field_not_uint;
                        continue;
                    }

                    if (foff < 0 || (foff & 3) != 0 || globals_size < 4 || foff > globals_size - 4) {
                        field_verdict = Verdict::bad_offset;
                        continue;
                    }

                    if (offset >= 0 && offset != foff) {
                        return {Verdict::bad_offset};  // two different flag words: not the shape this was made for
                    }

                    offset = foff;
                }
            }
        }

        if (offset < 0) {
            return {field_verdict};
        }

        // SRVs: one named *CustomStencilTexture with U32 elements (extended metadata tag 0 = element type)
        const auto* srvs = node_or_null(lists->ops[0]);

        for (size_t i = 0; srvs != nullptr && i < srvs->ops.size(); ++i) {
            const auto* r = node_or_null(srvs->ops[i]);

            if (r == nullptr || r->ops.size() < 9) {
                continue;
            }

            const auto* name = at(r->ops[2]);
            constexpr std::string_view suffix{"CustomStencilTexture"};

            if (name == nullptr || name->kind != Md::k_string || name->s.size() < suffix.size() ||
                std::string_view{name->s}.substr(name->s.size() - suffix.size()) != suffix) {
                continue;
            }

            const auto* ext = node_or_null(r->ops[8]);

            for (size_t q = 0; ext != nullptr && q + 1 < ext->ops.size(); q += 2) {
                int64_t etag{}, etype{};

                if (integer(ext->ops[q], etag) && etag == 0 && integer(ext->ops[q + 1], etype) && etype == 5) {
                    return {Verdict::flag, (uint32_t)offset};
                }
            }
        }

        return {Verdict::no_stencil_srv};
    }

private:
    const Md* at(uint64_t id_plus_1) const {
        return id_plus_1 == 0 || id_plus_1 > m.md.size() ? nullptr : &m.md[(size_t)(id_plus_1 - 1)];
    }

    const Md* node_or_null(uint64_t id_plus_1) const {
        const auto* n = at(id_plus_1);
        return n != nullptr && n->kind == Md::k_node ? n : nullptr;
    }

    const Md* node(uint64_t id) const { return node_or_null(id + 1); }  // a named-node operand (0-based)

    bool integer(uint64_t id_plus_1, int64_t& out) const {
        const auto* v = at(id_plus_1);

        if (v == nullptr || v->kind != Md::k_value || v->value >= m.values.size() || m.values[(size_t)v->value].kind != Value::integer) {
            return false;
        }

        out = m.values[(size_t)v->value].i;
        return true;
    }

    const Module& m;
};

inline Result from_part(const uint8_t* part, size_t size) {
    // DxilProgramHeader {u32 version, u32 size in dwords, DxilBitcodeHeader {u32 'DXIL', u32 version, u32 offset, u32 size}}
    if (size < 24 || rd32(part + 8) != fourcc('D', 'X', 'I', 'L')) {
        return {Verdict::not_dxil};  // e.g. fxc's STAT part (instruction counts, not DXIL)
    }

    const auto off = rd32(part + 16), len = rd32(part + 20);

    if (off > size - 8 || len > size - 8 - off) {
        return {Verdict::malformed};
    }

    Module mod{};

    if (!mod.read(part + 8 + off, len)) {
        return {Verdict::malformed};
    }

    return Rule{mod}.run();
}
}

// The verdict for one pixel shader's bytecode (as passed to pipeline creation). Never throws on bad input; an
// allocation failure (std::bad_alloc) is the only exception that can leave it.
inline Result read_flag_shader(const void* bytecode, size_t size) {
    using namespace detail;
    const auto* p = static_cast<const uint8_t*>(bytecode);

    if (p == nullptr || size < 32 || rd32(p) != fourcc('D', 'X', 'B', 'C')) {
        return {Verdict::not_dxil};
    }

    const auto total = rd32(p + 24), parts = rd32(p + 28);

    if (total > size || total < 32 || parts > 64 || parts > (total - 32) / 4) {
        return {Verdict::malformed};
    }

    const uint8_t* stat{};
    const uint8_t* dxil{};
    size_t stat_size{}, dxil_size{};

    for (uint32_t i = 0; i < parts; ++i) {
        const auto off = rd32(p + 32 + 4 * i);

        if (off > total - 8) {
            return {Verdict::malformed};
        }

        const auto cc = rd32(p + off), len = rd32(p + off + 4);

        if (len > total - 8 - off) {
            return {Verdict::malformed};
        }

        if (cc == fourcc('S', 'T', 'A', 'T')) {
            stat = p + off + 8;
            stat_size = len;
        } else if (cc == fourcc('D', 'X', 'I', 'L')) {
            dxil = p + off + 8;
            dxil_size = len;
        }
    }

    if (stat == nullptr && dxil == nullptr) {
        return {Verdict::not_dxil};
    }

    // STAT carries the reflection names when the build strips them from DXIL; dxc keeps them in DXIL otherwise
    Result first{Verdict::not_dxil};

    if (stat != nullptr) {
        first = from_part(stat, stat_size);
        first.from_stat = true;

        if (first.verdict == Verdict::flag) {
            return first;
        }
    }

    if (dxil != nullptr) {
        const auto r = from_part(dxil, dxil_size);

        if (r.verdict == Verdict::flag || stat == nullptr) {
            return r;
        }
    }

    return first;
}
}
