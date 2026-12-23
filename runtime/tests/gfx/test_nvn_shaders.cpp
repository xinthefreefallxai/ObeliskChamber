// SPDX-License-Identifier: GPL-3.0-or-later
// Shader cache (src/gfx/nvn/nvn_shaders.{h,cpp}): SHA-1 vectors, the control section, the cache's failure path, and the
// full offline cache: every block of the corpus manifest is looked up through shader_cache() and checked against the
// manifest (size, hash, stage, constants) and against the harness's results.tsv record (reflected bindings).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "nvn_shaders.h"
#include "nxrt/config.h"
#include "test_framework.h"
#include "project_root.h"
NXTEST_GROUP(gfx_nvn_shaders)

using namespace nxrt::nvn::be;
namespace fs = std::filesystem;

namespace {

const std::string kCorpusDirStr = nxtest::project_path("work/shader_cache/corpus_code");
const char* kCorpusDir = kCorpusDirStr.c_str();

bool read_file(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream in(s);
    while (std::getline(in, cur, sep)) out.push_back(cur);
    if (!s.empty() && s.back() == sep) out.push_back("");
    return out;
}

std::vector<std::string> sorted_tokens(const std::string& s) {
    std::vector<std::string> t;
    for (auto& x : split(s, ' '))
        if (!x.empty()) t.push_back(x);
    std::sort(t.begin(), t.end());
    return t;
}

// The control section of a block as the corpus files hold it (0x880 bytes), zeroed except what is set.
void make_control(uint8_t* ctrl, uint32_t code_size, uint32_t const_offset, uint32_t const_size) {
    std::memset(ctrl, 0, 0x880);
    auto put = [&](size_t off, uint32_t v) { std::memcpy(ctrl + off, &v, 4); };
    put(0, kShaderControlMagic);
    put(0x6f8, 0x100);
    put(0x6fc, const_size);
    put(0x700, const_offset);
    put(0x704, code_size);
    put(0x708, 0x30);
    put(0x748, 8);
    put(0x74c, 4);
    put(0x750, 2);
}

}  // namespace

NXTEST(sha1_standard_vectors) {
    CHECK_EQ(sha1_hex("", 0), std::string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK_EQ(sha1_hex("abc", 3), std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
    const std::string two_block = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK_EQ(sha1_hex(two_block.data(), two_block.size()), std::string("84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
    // One million 'a', fed in uneven pieces to exercise the buffering.
    Sha1 s;
    std::string a(1000000, 'a');
    size_t off = 0, step = 1;
    while (off < a.size()) {
        size_t n = std::min(step, a.size() - off);
        s.update(a.data() + off, n);
        off += n;
        step = step * 7 % 131 + 1;
    }
    uint8_t d[20];
    s.finish(d);
    char hex[41];
    for (int i = 0; i < 20; i++) std::snprintf(hex + 2 * i, 3, "%02x", d[i]);
    CHECK_EQ(std::string(hex), std::string("34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
}

// Numbers in a harness record that do not fit an int are refused (the parser used a 32-bit long and overflowed before its range check).
NXTEST(harness_numbers_out_of_range) {
    std::vector<HarnessResource> r;
    CHECK(parse_harness_resources("cb2147483647=s0b1", r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) CHECK_EQ(r[0].bank, 2147483647);
    CHECK(!parse_harness_resources("cb2147483648=s0b1", r));
    CHECK(!parse_harness_resources("cb4294967297=s0b1", r));      // wrapped to 1 with a 32-bit accumulator
    CHECK(!parse_harness_resources("cb99999999999=s0b1", r));
    CHECK(!parse_harness_resources("sb[c0+0x100000000]=s0b1", r));
}

NXTEST(shader_hash_is_sha1_prefix) {
    CHECK_EQ(shader_hash(reinterpret_cast<const uint8_t*>("abc"), 3), std::string("a9993e364706816a"));
}

NXTEST(read_control_fields) {
    uint8_t ctrl[0x880];
    make_control(ctrl, 0x1400, 0x1300, 0x18);
    ShaderControl c = read_control(ctrl);
    CHECK(c.valid);
    CHECK_EQ(c.code_size, 0x1400u);
    CHECK_EQ(c.const_offset, 0x1300u);
    CHECK_EQ(c.const_size, 0x18u);
    CHECK_EQ(c.program_start, 0x30u);
    CHECK_EQ(c.program_size, 0x100u);
    CHECK_EQ(c.local_size[0], 8u);
    CHECK_EQ(c.local_size[1], 4u);
    CHECK_EQ(c.local_size[2], 2u);
    std::memset(ctrl, 0, sizeof ctrl);
    CHECK(!read_control(ctrl).valid);
}

NXTEST(read_control_on_first_corpus_block) {
    std::string manifest, code, ctrl;
    if (!read_file(fs::path(kCorpusDir) / "manifest.tsv", manifest)) {
        nxtest::skip("corpus manifest missing");
        return;
    }
    auto lines = split(manifest, '\n');
    if (lines.size() < 2) {
        nxtest::skip("corpus manifest empty");
        return;
    }
    auto head = split(lines[0], '\t');
    auto row = split(lines[1], '\t');
    auto col = [&](const char* name) {
        for (size_t i = 0; i < head.size(); i++)
            if (head[i] == name) return row[i];
        return std::string();
    };
    if (!read_file(fs::path(kCorpusDir) / col("code_file"), code) ||
        !read_file(fs::path(kCorpusDir) / col("ctrl_file"), ctrl) || ctrl.size() < 0x880) {
        nxtest::skip("corpus files missing");
        return;
    }
    ShaderControl c = read_control(reinterpret_cast<const uint8_t*>(ctrl.data()));
    CHECK(c.valid);
    CHECK_EQ(uint64_t(c.code_size), uint64_t(code.size()));
    CHECK_EQ(uint64_t(c.const_offset), std::stoull(col("const_off"), nullptr, 16));
    CHECK_EQ(uint64_t(c.const_size), std::stoull(col("const_size"), nullptr, 16));
    CHECK_EQ(uint64_t(c.program_start), std::stoull(col("program_start"), nullptr, 16));
}

NXTEST(cache_missing_directory_fails_quietly) {
    ShaderCache c;
    CHECK(!c.open("D:/no/such/shader/cache"));
    CHECK(!c.is_open());
    uint8_t code[64] = {}, ctrl[0x880];
    make_control(ctrl, sizeof code, 0, 0);
    CHECK(c.find(code, ctrl) == nullptr);
    CHECK(c.find_by_hash("0123456789abcdef") == nullptr);
    CHECK_EQ(c.loaded(), size_t(0));
    CHECK_EQ(c.missing(), size_t(0));
}

NXTEST(cache_rejects_malformed_control) {
    ShaderCache c;
    uint8_t code[64] = {}, ctrl[0x880] = {};  // no magic
    CHECK(c.find(code, ctrl) == nullptr);
    CHECK(c.find(nullptr, ctrl) == nullptr);
}

NXTEST(corpus_all_blocks_through_shader_cache) {
    std::string manifest;
    if (!read_file(fs::path(kCorpusDir) / "manifest.tsv", manifest)) {
        nxtest::skip("corpus manifest missing");
        return;
    }
    if (!shader_cache().is_open()) {
        nxtest::skip("shader cache not open (no results.tsv in the configured or default folder)");
        return;
    }
    const fs::path dir(kCorpusDir);
    const std::string cache_dir = shader_cache().dir();
    std::string tsv;
    if (!read_file(fs::path(cache_dir) / "results.tsv", tsv)) {
        nxtest::skip("results.tsv unreadable");
        return;
    }
    std::unordered_map<std::string, std::string> resources;
    parse_results_tsv(tsv, resources);

    std::vector<std::string> head, failures, unknown;
    size_t rows = 0, found = 0, mismatches = 0, bindings = 0, with_storage = 0;
    std::map<std::string, size_t> stages, sources;
    auto fail_row = [&](const std::string& id, const std::string& why) {
        if (mismatches++ < 10) failures.push_back(id + ": " + why);
    };
    for (const std::string& raw : split(manifest, '\n')) {
        std::string line = raw;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto cells = split(line, '\t');
        if (cells.size() < 13) continue;
        if (head.empty()) {
            head = cells;
            continue;
        }
        auto col = [&](const char* name) {
            for (size_t i = 0; i < head.size(); i++)
                if (head[i] == name) return cells[i];
            return std::string();
        };
        rows++;
        const std::string id = col("id"), hash = col("code_sha1_16"), stage = col("stage");
        std::string code, ctrl;
        if (!read_file(dir / col("code_file"), code) || !read_file(dir / col("ctrl_file"), ctrl) || ctrl.size() < 0x880) {
            fail_row(id, "code or control file missing");
            continue;
        }
        const auto* cb = reinterpret_cast<const uint8_t*>(code.data());
        const auto* cc = reinterpret_cast<const uint8_t*>(ctrl.data());
        ShaderControl sc = read_control(cc);
        if (!sc.valid) {
            fail_row(id, "control magic");
            continue;
        }
        if (sc.code_size != code.size() || sc.code_size != std::stoul(col("code_size"), nullptr, 16)) {
            fail_row(id, "code size at control +0x704 differs from the file");
            continue;
        }
        if (shader_hash(cb, sc.code_size) != hash) {
            fail_row(id, "shader_hash(code) differs from code_sha1_16");
            continue;
        }
        const ShaderInfo* info = shader_cache().find(cb, cc);
        if (!info) {
            fail_row(id, "not found in the cache");
            continue;
        }
        found++;
        if (found == 1) {  // the same block again returns the same ShaderInfo, and find_by_hash sees it
            CHECK(shader_cache().find(cb, cc) == info);
            CHECK(shader_cache().find_by_hash(hash) == info);
        }
        if (info->hash != hash) fail_row(id, "ShaderInfo.hash differs");
        if (stage_name(info->stage) != stage) fail_row(id, "stage " + std::string(stage_name(info->stage)) + " vs " + stage);
        if (info->constants.size() != std::stoul(col("const_size"), nullptr, 16) ||
            info->constants.size() != sc.const_size)
            fail_row(id, "constant data length differs from const_size");
        auto rec = resources.find(hash);
        if (rec == resources.end()) {
            fail_row(id, "no results.tsv record");
        } else {
            std::string mine = describe_like_harness(info->refl);
            if (sorted_tokens(mine) != sorted_tokens(rec->second))
                fail_row(id, "reflected \"" + mine + "\" vs harness \"" + rec->second + "\"");
        }
        stages[stage_name(info->stage)]++;
        bool storage = false;
        for (const auto& b : info->refl.bindings) {
            bindings++;
            sources[source_name(b.nvn.source)]++;
            if (b.nvn.source == NvnSource::Unknown) {
                unknown.push_back(id + " set" + std::to_string(b.set) + " binding" + std::to_string(b.binding) + " " +
                                  b.name);
                fail_row(id, "binding " + b.name + " has no NVN meaning");
            }
            if (b.type == DescriptorType::StorageBuffer) storage = true;
        }
        if (storage) with_storage++;
    }

    std::printf("corpus: %zu blocks checked, %zu found in %s, %zu mismatches, %zu bindings, %zu blocks with storage "
                "buffers\n",
                rows, found, cache_dir.c_str(), mismatches, bindings, with_storage);
    for (auto& [k, v] : stages) std::printf("  stage %-9s %zu\n", k.c_str(), v);
    for (auto& [k, v] : sources) std::printf("  binding %-28s %zu\n", k.c_str(), v);
    for (auto& u : unknown) std::printf("  UNKNOWN meaning: %s\n", u.c_str());
    for (auto& f : failures) std::printf("  FAIL %s\n", f.c_str());
    std::printf("  loaded %zu, missing %zu\n", shader_cache().loaded(), shader_cache().missing());
    CHECK(rows > 0);
    CHECK_EQ(found, rows);
    CHECK_EQ(mismatches, size_t(0));
}

// The fingerprint the pipeline lists carry: it follows the translator build (journal.tsv's first line) and the edited modules, not
// the timings in results.tsv. No real shaders needed.
NXTEST(cache_fingerprint_follows_translation) {
    const fs::path root = fs::temp_directory_path() / "nxrt_test_fingerprint";
    const fs::path dir = root / "spirv", edited = root / "edited";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(dir);
    fs::create_directories(edited);
    nxrt::config_set("nvn", "shader_order", "");
    auto put = [](const fs::path& p, const std::string& s) { std::ofstream(p, std::ios::binary | std::ios::trunc) << s; };
    auto of = [&dir] {
        ShaderCache c;
        CHECK(c.open(dir.generic_string()));
        return c.fingerprint();
    };
    const std::string tsv = "hash\tms\tresources\n0123456789abcdef\t1.0\t\n";
    put(dir / "results.tsv", tsv);
    put(dir / "journal.tsv", "# spirv_harness journal\t3\taaaaaaaaaaaa\t\nbegin\t0123456789abcdef\n");
    const std::string first = of();
    CHECK_EQ(first.size(), 16u);
    put(dir / "results.tsv", "hash\tms\tresources\n0123456789abcdef\t25.0\t\n");
    put(dir / "journal.tsv", "# spirv_harness journal\t3\taaaaaaaaaaaa\t\n");
    CHECK(of() == first);                                                    // same translator: other timings, resumed journal
    put(dir / "journal.tsv", "# spirv_harness journal\t3\tbbbbbbbbbbbb\t\n");
    const std::string translated = of();
    CHECK(translated != first);
    put(edited / "0123456789abcdef.spv", "one");
    const std::string edit_one = of();
    CHECK(edit_one != translated);
    put(edited / "0123456789abcdef.spv", "two");
    CHECK(of() != edit_one);
    nxrt::config_set("nvn", "shader_order", "shader_order.txt");
    fs::remove_all(root, ec);
}

// The preload pack (nvn_shaders.cpp "the preload pack") round trip: a cache whose order file lists 40 real shaders writes
// <dir>.preload.pack.new after its boot preload; the next cache renames it to preload.pack and serves those shaders from it with the
// .spv files gone. Real .spv files because load_stub reflects them; skipped without a shader cache.
NXTEST(preload_pack_round_trip) {
    if (!shader_cache().is_open()) {
        nxtest::skip("shader cache not open (no results.tsv in the configured or default folder)");
        return;
    }
    std::string tsv;
    if (!read_file(fs::path(shader_cache().dir()) / "results.tsv", tsv)) {
        nxtest::skip("results.tsv unreadable");
        return;
    }
    const fs::path dir = fs::temp_directory_path() / "nxrt_test_preload_pack" / "spirv";
    std::error_code ec;
    fs::remove_all(dir.parent_path(), ec);
    fs::create_directories(dir);
    std::vector<std::string> lines = split(tsv, '\n'), hashes;
    std::string out_tsv = lines[0] + "\n", order;
    for (size_t i = 1; i < lines.size() && hashes.size() < 40; i++) {
        const std::string hash = lines[i].substr(0, lines[i].find('\t'));
        if (hash.size() != 16 || !fs::copy_file(fs::path(shader_cache().dir()) / (hash + ".spv"), dir / (hash + ".spv"), ec)) continue;
        hashes.push_back(hash);
        out_tsv += lines[i] + "\n";
        order += hash + "\n";
    }
    if (hashes.size() < 40) {
        nxtest::skip("fewer than 40 .spv files in the shader cache");
        return;
    }
    std::ofstream(dir / "results.tsv", std::ios::binary) << out_tsv;
    std::ofstream(dir.parent_path() / "order.txt", std::ios::binary) << order;
    const std::string order_path = (dir.parent_path() / "order.txt").string(), dir_s = dir.generic_string();
    nxrt::config_set("nvn", "shader_order", order_path.c_str());
    const fs::path fresh = dir.parent_path() / "spirv.preload.pack.new", pack = dir.parent_path() / "spirv.preload.pack";
    {
        ShaderCache c;
        CHECK(c.open(dir_s));
        for (int i = 0; i < 300 && !fs::exists(fresh); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // the writer runs after the preload
    }
    CHECK(fs::exists(fresh));
    for (const std::string& h : hashes) fs::remove(dir / (h + ".spv"));
    {
        ShaderCache c;
        CHECK(c.open(dir_s));
        CHECK(fs::exists(pack) && !fs::exists(fresh));
        size_t served = 0;
        for (const std::string& h : hashes)
            if (const ShaderInfo* s = c.load_stub(h); s && !s->spirv.empty()) served++;
        CHECK_EQ(served, hashes.size());
    }
    nxrt::config_set("nvn", "shader_order", "shader_order.txt");
    fs::remove_all(dir.parent_path(), ec);
}

// [nvn] shader_pack_all (default on): the pack written after the boot preload holds every shader of results.tsv, not only the order file's
// (10 of 40 here); with the .spv files gone the next cache serves all 40 from it (resident: from memory). The order file gets the shaders
// the game loads within a few seconds (its own writer thread), not only at a shutdown.
NXTEST(preload_pack_all_shaders) {
    if (!shader_cache().is_open()) {
        nxtest::skip("shader cache not open (no results.tsv in the configured or default folder)");
        return;
    }
    std::string tsv;
    if (!read_file(fs::path(shader_cache().dir()) / "results.tsv", tsv)) {
        nxtest::skip("results.tsv unreadable");
        return;
    }
    const fs::path dir = fs::temp_directory_path() / "nxrt_test_pack_all" / "spirv";
    std::error_code ec;
    fs::remove_all(dir.parent_path(), ec);
    fs::create_directories(dir);
    std::vector<std::string> lines = split(tsv, '\n'), hashes;
    std::string out_tsv = lines[0] + "\n", order;
    for (size_t i = 1; i < lines.size() && hashes.size() < 40; i++) {
        const std::string hash = lines[i].substr(0, lines[i].find('\t'));
        if (hash.size() != 16 || !fs::copy_file(fs::path(shader_cache().dir()) / (hash + ".spv"), dir / (hash + ".spv"), ec)) continue;
        hashes.push_back(hash);
        out_tsv += lines[i] + "\n";
        if (hashes.size() <= 10) order += hash + "\n";
    }
    if (hashes.size() < 40) {
        nxtest::skip("fewer than 40 .spv files in the shader cache");
        return;
    }
    std::ofstream(dir / "results.tsv", std::ios::binary) << out_tsv;
    std::ofstream(dir.parent_path() / "order.txt", std::ios::binary) << order;
    const std::string order_path = (dir.parent_path() / "order.txt").string(), dir_s = dir.generic_string();
    nxrt::config_set("nvn", "shader_order", order_path.c_str());
    const fs::path fresh = dir.parent_path() / "spirv.preload.pack.new", pack = dir.parent_path() / "spirv.preload.pack";
    {
        ShaderCache c;
        CHECK(c.open(dir_s));
        for (int i = 0; i < 600 && !fs::exists(fresh); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    CHECK(fs::exists(fresh));
    for (const std::string& h : hashes) fs::remove(dir / (h + ".spv"));
    {
        ShaderCache c;
        CHECK(c.open(dir_s));
        CHECK(fs::exists(pack) && !fs::exists(fresh));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));       // the resident read of the pack
        size_t served = 0;
        for (const std::string& h : hashes)
            if (const ShaderInfo* s = c.load_stub(h); s && !s->spirv.empty()) served++;
        CHECK_EQ(served, hashes.size());
    }
    nxrt::config_set("nvn", "shader_order", "shader_order.txt");
    fs::remove_all(dir.parent_path(), ec);
}

// Reflection of written / atomic storage (fefw-recomp e218e54 and ebdb5a1, metrist38): the SPIR-V opcode numbers of the pointer
// instructions, image atomics through OpImageTexelPointer, float atomics, and pointers chosen by OpSelect.
NXTEST(reflect_storage_written_and_atomic) {
    std::vector<uint32_t> spv = {0x07230203u, 0x00010300u, 0u, 80u, 0u};
    auto op = [&](uint32_t opcode, std::initializer_list<uint32_t> operands) {
        spv.push_back(static_cast<uint32_t>((operands.size() + 1) << 16) | opcode);
        spv.insert(spv.end(), operands.begin(), operands.end());
    };
    op(15, {5, 1, 0x6e69616du, 0});                   // OpEntryPoint GLCompute %1 "main"
    const uint32_t vars[] = {20, 21, 22, 23, 24, 25};  // set 1 bindings 0..5
    for (uint32_t i = 0; i < 6; ++i) { op(71, {vars[i], 34, 1}); op(71, {vars[i], 33, i}); }
    op(71, {26, 34, 3}); op(71, {26, 33, 0});         // set 3 binding 0: a storage texel buffer
    op(71, {13, 2});                                  // the struct is a Block
    op(19, {2});                                      // %2 void
    op(33, {3, 2});                                   // %3 fn void()
    op(22, {10, 32});                                 // %10 float
    op(21, {11, 32, 0});                              // %11 uint
    op(20, {12});                                     // %12 bool
    op(30, {13, 10});                                 // %13 struct { float }
    op(32, {14, 12, 13});                             // %14 ptr StorageBuffer struct
    op(32, {15, 12, 10});                             // %15 ptr StorageBuffer float
    op(25, {16, 11, 5, 0, 0, 0, 2, 33});              // %16 image uint Buffer sampled=2 R32ui
    op(32, {17, 0, 16});                              // %17 ptr UniformConstant image
    op(32, {18, 11, 11});                             // %18 ptr Image uint
    op(43, {11, 40, 0});                              // %40 uint 0
    op(43, {10, 41, 0x3f800000u});                    // %41 float 1.0
    op(41, {12, 42});                                 // %42 true
    for (uint32_t v : vars) op(59, {14, v, 12});      // the six buffers
    op(59, {17, 26, 0});                              // the texel buffer
    op(54, {2, 1, 0, 3});                             // OpFunction
    op(248, {50});                                    // OpLabel
    op(65, {15, 51, 20, 40});                         // binding 0: loaded only
    op(61, {10, 52, 51});
    op(68, {11, 53, 25, 0});                          // binding 5: OpArrayLength only (68 is not a pointer instruction)
    op(65, {15, 54, 21, 40});                         // binding 1: stored to
    op(62, {54, 52});
    op(65, {15, 55, 22, 40});                         // binding 2: OpAtomicFAddEXT
    op(6035, {10, 56, 55, 40, 40, 41});
    op(65, {15, 57, 23, 40});                         // binding 3: chosen by OpSelect, then stored to
    op(169, {15, 58, 42, 54, 57});
    op(62, {58, 41});
    op(70, {15, 59, 24, 40, 40});                     // binding 4: OpInBoundsPtrAccessChain (70), then stored to
    op(62, {59, 41});
    op(60, {18, 60, 26, 40, 40});                     // texel buffer: OpImageTexelPointer, then OpAtomicIAdd
    op(234, {11, 61, 60, 40, 40, 40});
    op(253, {});                                      // OpReturn
    op(56, {});                                       // OpFunctionEnd

    ShaderReflection refl;
    std::string err;
    REQUIRE(reflect_spirv(spv.data(), spv.size(), refl, &err));
    const DescriptorBinding* b[6];
    for (uint32_t i = 0; i < 6; ++i) { b[i] = refl.find(1, i); REQUIRE(b[i] != nullptr); }
    const DescriptorBinding* tb = refl.find(3, 0);
    REQUIRE(tb != nullptr);
    CHECK(!b[0]->written && !b[0]->atomic);
    CHECK(b[1]->written && !b[1]->atomic);
    CHECK(b[2]->written && b[2]->atomic);
    CHECK(b[3]->written && !b[3]->atomic);
    CHECK(b[4]->written && !b[4]->atomic);
    CHECK(!b[5]->written && !b[5]->atomic);
    CHECK(tb->written && tb->atomic);
}
