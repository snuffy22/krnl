// NVIDIA GF100 PGRAPH table generator: converts Linux nouveau sources to gr_gf100_data.h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// usage: nvgen <linux-tree> <output.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Fields = std::vector<std::string>;

enum class Kind { Init, Pack, U32, Other };

struct Array {
    std::string name;
    Kind kind = Kind::Other;
    int file = 0;
    int line = 0;
    std::vector<Fields> elems;
};

struct Source {
    std::string rel;       // path relative to the gr/ directory
    std::string text;      // comments and literals blanked, newlines kept
    std::string raw;
};

[[noreturn]] void fail(const std::string& msg) { throw std::runtime_error(msg); }

std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) fail("cannot open " + path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Blank comments with spaces (keeping newlines) so offsets and line numbers stay valid.
std::string stripComments(std::string_view s) {
    std::string out(s);
    for (size_t i = 0; i < s.size(); ++i) {
        if (s.substr(i, 2) == "//") {
            for (; i < s.size() && s[i] != '\n'; ++i) out[i] = ' ';
        } else if (s.substr(i, 2) == "/*") {
            const size_t end = s.find("*/", i + 2);
            const size_t stop = end == std::string_view::npos ? s.size() : end + 2;
            for (; i < stop; ++i)
                if (s[i] != '\n') out[i] = ' ';
            --i;
        } else if (s[i] == '"' || s[i] == '\'') {
            const char q = s[i];
            for (++i; i < s.size() && s[i] != q; ++i)
                if (s[i] == '\\') ++i;
        }
    }
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

bool isIdent(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

size_t matchBrace(std::string_view s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        if (s[i] == '{') ++depth;
        else if (s[i] == '}' && --depth == 0) return i;
    }
    fail("unbalanced braces");
}

// Split at top-level commas; empty trailing items are dropped.
std::vector<std::string_view> splitTop(std::string_view s) {
    std::vector<std::string_view> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i < s.size() && s[i] == '{') ++depth;
        else if (i < s.size() && s[i] == '}') --depth;
        else if (i == s.size() || (s[i] == ',' && depth == 0)) {
            if (auto t = trim(s.substr(start, i - start)); !t.empty()) out.push_back(t);
            start = i + 1;
        }
    }
    return out;
}

Fields parseElem(std::string_view e) {
    Fields f;
    if (e.front() != '{') {
        f.emplace_back(e);
        return f;
    }
    for (auto t : splitTop(e.substr(1, e.size() - 2))) f.emplace_back(t);
    return f;
}

int lineOf(std::string_view s, size_t pos) {
    return 1 + static_cast<int>(std::count(s.begin(), s.begin() + pos, '\n'));
}

// Declaration text preceding an identifier, back to the previous statement boundary.
std::string declType(std::string_view s, size_t nameStart) {
    size_t b = s.find_last_of(";}#", nameStart == 0 ? 0 : nameStart - 1);
    if (b == std::string_view::npos) b = 0;
    else if (s[b] == '#') b = s.find('\n', b);
    else ++b;
    std::string out;
    for (char c : s.substr(b, nameStart - b)) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
            out += c;
        }
    }
    return std::string(trim(out));
}

Kind classify(std::string_view type) {
    if (type.ends_with("gf100_gr_init") || type.ends_with("NvGrInit")) return Kind::Init;
    if (type.ends_with("gf100_gr_pack") || type.ends_with("NvGrPack")) return Kind::Pack;
    if (type.ends_with("uint32_t") || type.ends_with("u32")) return Kind::U32;
    return Kind::Other;
}

// All "name[] = { ... }" array definitions.
std::vector<Array> parseArrays(std::string_view s, int file) {
    std::vector<Array> out;
    for (size_t pos = 0; (pos = s.find("[]", pos)) != std::string_view::npos; pos += 2) {
        size_t q = pos + 2;
        while (q < s.size() && std::isspace(static_cast<unsigned char>(s[q]))) ++q;
        if (q >= s.size() || s[q] != '=') continue;
        for (++q; q < s.size() && std::isspace(static_cast<unsigned char>(s[q])); ++q) {}
        if (q >= s.size() || s[q] != '{') continue;
        size_t n = pos;
        while (n > 0 && isIdent(s[n - 1])) --n;
        if (n == pos) continue;
        Array a;
        a.name = std::string(s.substr(n, pos - n));
        a.kind = classify(declType(s, n));
        a.file = file;
        a.line = lineOf(s, n);
        const size_t close = matchBrace(s, q);
        for (auto e : splitTop(s.substr(q + 1, close - q - 1))) a.elems.push_back(parseElem(e));
        out.push_back(std::move(a));
        pos = close;
    }
    return out;
}

// Designated initializer fields of "name = { .a = x, .b.c = y, ... }".
std::map<std::string, std::string> parseStruct(std::string_view s, std::string_view name) {
    for (size_t pos = 0; (pos = s.find(name, pos)) != std::string_view::npos; pos += name.size()) {
        if ((pos > 0 && isIdent(s[pos - 1])) || isIdent(s[pos + name.size()])) continue;
        size_t q = pos + name.size();
        while (q < s.size() && std::isspace(static_cast<unsigned char>(s[q]))) ++q;
        if (s.substr(q, 1) != "=") continue;
        for (++q; q < s.size() && std::isspace(static_cast<unsigned char>(s[q])); ++q) {}
        if (s.substr(q, 1) != "{") continue;
        std::map<std::string, std::string> out;
        for (auto e : splitTop(s.substr(q + 1, matchBrace(s, q) - q - 1))) {
            const size_t eq = e.find('=');
            if (e.front() != '.' || eq == std::string_view::npos) continue;
            auto v = trim(e.substr(eq + 1));
            if (v.starts_with('&')) v.remove_prefix(1);
            out.emplace(trim(e.substr(1, eq - 1)), trim(v));
        }
        return out;
    }
    return {};
}

uint64_t num(std::string_view s) {
    const std::string t(s);
    size_t used = 0;
    const uint64_t v = std::stoull(t, &used, 0);
    if (used != t.size()) fail("bad number: " + t);
    return v;
}

// gf100_grctx_init_9097_0 -> Gf100GrctxInit9097_0
std::string camel(std::string_view n) {
    std::string out;
    bool prevNumeric = false;
    size_t start = 0;
    while (start <= n.size()) {
        size_t end = n.find('_', start);
        if (end == std::string_view::npos) end = n.size();
        std::string part(n.substr(start, end - start));
        if (!part.empty()) {
            const bool numeric = std::isdigit(static_cast<unsigned char>(part[0]));
            if (numeric && prevNumeric) out += '_';
            part[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(part[0])));
            out += part;
            prevNumeric = numeric;
        }
        start = end + 1;
    }
    return out;
}

// nouveau MIT notice from a source file: the leading block comment, decorations removed.
std::vector<std::string> notice(std::string_view raw) {
    const size_t b = raw.find("/*"), e = raw.find("*/");
    if (b != 0 || e == std::string_view::npos) fail("no leading notice");
    std::vector<std::string> out;
    std::istringstream in(std::string(raw.substr(2, e - 2)));
    for (std::string l; std::getline(in, l);) {
        auto v = trim(l);
        if (v.starts_with('*')) v.remove_prefix(1);
        if (v.starts_with(' ')) v.remove_prefix(1);
        out.emplace_back(v);
    }
    while (!out.empty() && out.front().empty()) out.erase(out.begin());
    while (!out.empty() && out.back().empty()) out.pop_back();
    return out;
}

struct Table {
    const Array* src;
    std::string out;    // emitted C++ name
};

class Generator {
public:
    explicit Generator(std::string tree) : tree_(std::move(tree)) {}

    void load(const std::vector<std::string>& files) {
        for (const auto& rel : files) {
            Source s;
            s.rel = rel;
            s.raw = readFile(grDir() + rel);
            s.text = stripComments(s.raw);
            const int idx = static_cast<int>(srcs_.size());
            for (auto& a : parseArrays(s.text, idx)) {
                const std::string n = a.name;
                if (!arrays_.emplace(n, std::move(a)).second) fail("duplicate symbol " + n);
            }
            srcs_.push_back(std::move(s));
        }
    }

    // Follow gf100_gr (the 0xC0 gr func) through mmio, grctx and the falcon ucode.
    void resolve(std::string_view root) {
        const auto gr = structFields(root);
        addPack(field(gr, "mmio"));
        for (const auto& [f, v] : structFields(field(gr, "grctx")))
            if (auto it = arrays_.find(v); it != arrays_.end() && it->second.kind == Kind::Pack)
                addPack(v);
        for (auto [unit, out] : {std::pair{"fecs", "Fecs"}, std::pair{"gpccs", "Gpccs"}}) {
            const auto uc = structFields(field(gr, std::string(unit) + ".ucode"));
            addRaw(field(uc, "code.data"), std::string("kNvGf100") + out + "Code");
            addRaw(field(uc, "data.data"), std::string("kNvGf100") + out + "Data");
        }
        std::ranges::sort(tables_, {}, [](const Table& t) { return std::pair{t.src->file, t.src->line}; });
    }

    std::string emit() const {
        std::string o;
        o += "// NVIDIA GF100 PGRAPH init tables and FECS/GPCCS firmware (generated from Linux nouveau)\n";
        o += "// Copyright (C) 2026 René Rebe <rene@exactco.de>\n";
        o += "// SPDX-License-Identifier: GPL-2.0-only\n//\n";
        o += std::format("// Source: {} ({}) drivers/gpu/drm/nouveau/nvkm/engine/gr:", treeName(), kernelVersion());
        for (const auto& s : srcs_) o += " " + s.rel;
        o += "\n// Regenerate with gpu/drivers/nv-fermi/gen/nvgen.cc; do not edit.\n//\n";
        o += noticeText();
        o += "\n#pragma once\n\n#include <stdint.h>\n\nnamespace fb::nvf {\n\n";
        o += "struct NvGrInit { uint32_t addr; uint32_t count; uint32_t pitch; uint64_t data; };\n";
        o += "struct NvGrPack { const NvGrInit* init; uint32_t type; };\n";
        for (const auto& t : tables_) {
            const Array& a = *t.src;
            o += std::format("\n// nouveau {} ({}:{})\n", a.name, srcs_[a.file].rel, a.line);
            switch (a.kind) {
            case Kind::Init:
                o += std::format("inline constexpr NvGrInit {}[] = {{\n", t.out);
                for (const auto& e : a.elems) {
                    if (e.empty()) {
                        o += "    {0, 0, 0, 0},\n";
                        continue;
                    }
                    if (e.size() != 4) fail("bad init entry in " + a.name);
                    if (num(e[1]) > 0xff) fail("count exceeds u8 in " + a.name);
                    const uint64_t d = num(e[3]);
                    o += std::format("    {{0x{:06x}, {}, 0x{:02x}, 0x{:0{}x}}},\n", num(e[0]), num(e[1]),
                                     num(e[2]), d, d >> 32 ? 16 : 8);
                }
                break;
            case Kind::Pack:
                o += std::format("inline constexpr NvGrPack {}[] = {{\n", t.out);
                for (const auto& e : a.elems) {
                    if (e.empty()) {
                        o += "    {nullptr, 0},\n";
                        continue;
                    }
                    const uint64_t type = e.size() > 1 ? num(e[1]) : 0;
                    o += type ? std::format("    {{{}, 0x{:x}}},\n", outName(e[0]), type)
                              : std::format("    {{{}, 0}},\n", outName(e[0]));
                }
                break;
            default:
                o += std::format("inline constexpr uint32_t {}[] = {{", t.out);
                for (size_t i = 0; i < a.elems.size(); ++i)
                    o += std::format("{}0x{:08x},", i % 8 ? " " : "\n    ", num(a.elems[i].at(0)));
                o += "\n";
            }
            o += "};\n";
        }
        o += "\n} // namespace fb::nvf\n";
        return o;
    }

    // Re-parse the written header and compare every table entry against the nouveau source.
    bool verify(const std::string& header) const {
        const std::string text = stripComments(header);
        std::map<std::string, Array> gen;
        for (auto& a : parseArrays(text, 0)) gen.emplace(a.name, std::move(a));
        bool ok = gen.size() == tables_.size();
        std::printf("%-34s %-38s %-26s %6s %6s\n", "table", "nouveau symbol", "source", "src", "hdr");
        for (const auto& t : tables_) {
            const Array& s = *t.src;
            auto it = gen.find(t.out);
            const size_t srcN = entries(s), hdrN = it == gen.end() ? 0 : entries(it->second);
            const bool same = it != gen.end() && it->second.kind == s.kind && equal(s, it->second);
            ok &= same && srcN == hdrN;
            std::printf("%-34s %-38s %-26s %6zu %6zu %s\n", t.out.c_str(), s.name.c_str(),
                        std::format("{}:{}", srcs_[s.file].rel, s.line).c_str(), srcN, hdrN,
                        same && srcN == hdrN ? "OK" : "MISMATCH");
        }
        std::printf("%zu tables, %s\n", tables_.size(), ok ? "all verified" : "VERIFICATION FAILED");
        return ok;
    }

private:
    std::string grDir() const { return tree_ + "/drivers/gpu/drm/nouveau/nvkm/engine/gr/"; }

    std::string treeName() const {
        std::string_view t = tree_;
        while (t.ends_with('/')) t.remove_suffix(1);
        return std::string(t.substr(t.find_last_of('/') + 1));
    }

    std::string kernelVersion() const {
        std::map<std::string, std::string> v;
        std::istringstream in(readFile(tree_ + "/Makefile"));
        for (std::string l; std::getline(in, l) && v.size() < 3;)
            for (const char* k : {"VERSION", "PATCHLEVEL", "SUBLEVEL"})
                if (l.starts_with(std::string(k) + " = ")) v[k] = l.substr(std::string(k).size() + 3);
        return std::format("Linux {}.{}.{}", v["VERSION"], v["PATCHLEVEL"], v["SUBLEVEL"]);
    }

    // MIT notices of the C sources and of the .fuc3 sources the .fuc3.h files are built from;
    // identical permission text is printed once below the collected copyright lines.
    std::string noticeText() const {
        std::vector<std::vector<std::string>> ns;
        for (const auto& s : srcs_) {
            std::string rel = s.rel;
            if (rel.ends_with(".fuc3.h")) rel.resize(rel.size() - 2);
            ns.push_back(notice(readFile(grDir() + rel)));
        }
        std::vector<std::string> copyright, authors, body;
        bool shared = true;
        for (const auto& n : ns) {
            std::vector<std::string> b;
            for (const auto& l : n) {
                auto& dst = l.starts_with("Copyright") ? copyright : l.starts_with("Authors:") ? authors : b;
                if (&dst == &b || std::ranges::find(dst, l) == dst.end()) dst.push_back(l);
            }
            while (!b.empty() && b.back().empty()) b.pop_back();
            while (!b.empty() && b.front().empty()) b.erase(b.begin());
            if (body.empty()) body = b;
            shared &= b == body;
        }
        std::string o;
        auto put = [&o](const std::string& l) { o += l.empty() ? "//\n" : "// " + l + "\n"; };
        if (!shared) {
            for (const auto& n : ns) {
                std::ranges::for_each(n, put);
                o += "//\n";
            }
            return o;
        }
        std::ranges::for_each(copyright, put);
        o += "//\n";
        std::ranges::for_each(body, put);
        o += "//\n";
        std::ranges::for_each(authors, put);
        return o;
    }

    std::map<std::string, std::string> structFields(std::string_view name) const {
        for (const auto& s : srcs_)
            if (auto f = parseStruct(s.text, name); !f.empty()) return f;
        fail("struct initializer not found: " + std::string(name));
    }

    static const std::string& field(const std::map<std::string, std::string>& f, const std::string& k) {
        auto it = f.find(k);
        if (it == f.end()) fail("missing field ." + k);
        return it->second;
    }

    const Array& array(const std::string& n, Kind k) const {
        auto it = arrays_.find(n);
        if (it == arrays_.end() || it->second.kind != k) fail("array not found or wrong type: " + n);
        return it->second;
    }

    bool known(const std::string& n) const {
        return std::ranges::any_of(tables_, [&](const Table& t) { return t.src->name == n; });
    }

    void add(const Array& a, std::string out) {
        if (!known(a.name)) tables_.push_back({&a, std::move(out)});
    }

    void addPack(const std::string& n) {
        const Array& p = array(n, Kind::Pack);
        for (const auto& e : p.elems)
            if (!e.empty()) add(array(e.at(0), Kind::Init), "kNv" + camel(e.at(0)));
        add(p, "kNv" + camel(n));
    }

    void addRaw(const std::string& n, std::string out) { add(array(n, Kind::U32), std::move(out)); }

    std::string outName(const std::string& n) const {
        auto it = std::ranges::find_if(tables_, [&](const Table& t) { return t.src->name == n; });
        if (it == tables_.end()) fail("unresolved reference " + n);
        return it->out;
    }

    // Entries excluding the trailing sentinel.
    static size_t entries(const Array& a) {
        size_t n = a.elems.size();
        if (a.kind == Kind::Init && n && (a.elems.back().empty() || a.elems.back() == Fields{"0", "0", "0", "0"})) --n;
        if (a.kind == Kind::Pack && n && (a.elems.back().empty() || a.elems.back() == Fields{"nullptr", "0"})) --n;
        return n;
    }

    bool equal(const Array& s, const Array& g) const {
        if (s.elems.size() != g.elems.size()) return false;
        for (size_t i = 0; i < s.elems.size(); ++i) {
            const Fields& a = s.elems[i];
            const Fields& b = g.elems[i];
            if (s.kind == Kind::Pack) {
                const bool nil = a.empty();
                if (nil != (b.at(0) == "nullptr")) return false;
                if (!nil && outName(a.at(0)) != b.at(0)) return false;
                if ((a.size() > 1 ? num(a[1]) : 0) != num(b.at(1))) return false;
                continue;
            }
            const size_t w = s.kind == Kind::Init ? 4 : 1;
            if (b.size() != w || (!a.empty() && a.size() != w)) return false;
            for (size_t k = 0; k < w; ++k)
                if ((a.empty() ? 0 : num(a[k])) != num(b[k])) return false;
        }
        return true;
    }

    std::string tree_;
    std::vector<Source> srcs_;
    std::map<std::string, Array> arrays_;
    std::vector<Table> tables_;
};

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <linux-tree> <output.h>\n", argv[0]);
        return 2;
    }
    try {
        Generator g(argv[1]);
        g.load({"gf100.c", "ctxgf100.c", "fuc/hubgf100.fuc3.h", "fuc/gpcgf100.fuc3.h"});
        g.resolve("gf100_gr");
        const std::string header = g.emit();
        std::ofstream(argv[2], std::ios::binary) << header;
        return g.verify(readFile(argv[2])) ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "nvgen: %s\n", e.what());
        return 1;
    }
}
