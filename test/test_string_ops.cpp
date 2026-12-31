#include <gtest/gtest.h>
#include "test_types.h"

#include <qdb/kernel/lib.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/modules/qumirdb_types.h>
#include <qdb/modules/qumirdb_runtime.h>

#include "qumirdb_source_module.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/runner/runner_llvm.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::unique_ptr<NQumir::TLLVMRunner> CompileStringOperation(
    const std::string& entryName,
    void*& entry)
{
    auto library = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(),
        NQdb::NKernel::ReadKernel("aggregation", "string_ops.oz"));
    if (!library) {
        ADD_FAILURE() << library.error().ToString();
        return {};
    }

    NQumir::TLLVMRunnerOptions options;
    options.CoreInput = true;
    options.NativeCode = true;
    options.AllowOverloads = true;
    NQdb::NTest::ConfigureQumirDbSourceModule(options);
    auto runner = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes());
    auto program = NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(
        NQumir::TLocation{}, std::move(*library));
    NQdb::NTest::AddQumirDbUse(program);
    std::string error;
    entry = runner->CompileKernelAst(program, entryName, &error);
    EXPECT_NE(entry, nullptr) << error;
    return runner;
}

NQdb::TStringView View(const std::string& value) {
    return {
        .Data = reinterpret_cast<uint8_t*>(const_cast<char*>(value.data())),
        .Size = static_cast<int64_t>(value.size()),
    };
}

TEST(QumirDbStringOps, LikeFastPathsMatchByteSemantics) {
    auto sv = [](std::string_view s) {
        return qdb_string_view{
            reinterpret_cast<const uint8_t*>(s.data()),
            static_cast<int64_t>(s.size())};
    };
    EXPECT_EQ(qdb_like_equals(sv("google"), sv("google")), 1);
    EXPECT_EQ(qdb_like_equals(sv("google"), sv("googl")), 0);
    EXPECT_EQ(qdb_like_equals(sv(""), sv("")), 1);

    EXPECT_EQ(qdb_like_prefix(sv("google.com"), sv("google")), 1);
    EXPECT_EQ(qdb_like_prefix(sv("a.google"), sv("google")), 0);
    EXPECT_EQ(qdb_like_prefix(sv("x"), sv("")), 1);
    EXPECT_EQ(qdb_like_prefix(sv(""), sv("g")), 0);

    EXPECT_EQ(qdb_like_suffix(sv("a.google"), sv("google")), 1);
    EXPECT_EQ(qdb_like_suffix(sv("google.com"), sv("google")), 0);
    EXPECT_EQ(qdb_like_suffix(sv("x"), sv("")), 1);

    EXPECT_EQ(qdb_like_contains(sv("a.google.com"), sv("google")), 1);
    EXPECT_EQ(qdb_like_contains(sv("a.bing.com"), sv("google")), 0);
    EXPECT_EQ(qdb_like_contains(sv("goog"), sv("google")), 0);
    EXPECT_EQ(qdb_like_contains(sv("anything"), sv("")), 1);
}

// The oz kernel must agree with the C++ reference around every block boundary.
TEST(QumirDbStringOps, LikeContainsKernelMatchesReference) {
    auto library = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(),
        "(block (fun like_contains_entry"
        " ((var str StringView) (var lit StringView)) -> i64"
        " (block (return (call qdb_like_contains str lit)))))");
    ASSERT_TRUE(library) << library.error().ToString();
    NQumir::TLLVMRunnerOptions options;
    options.CoreInput = true;
    options.NativeCode = true;
    options.AllowOverloads = true;
    NQdb::NTest::ConfigureQumirDbSourceModule(options);
    NQumir::TLLVMRunner runner(options, nullptr, &NQdb::TestTypes());
    auto program = NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(
        NQumir::TLocation{}, std::move(*library));
    NQdb::NTest::AddQumirDbUse(program);
    std::string error;
    void* entry = runner.CompileKernelAst(program, "like_contains_entry", &error);
    ASSERT_NE(entry, nullptr) << error;
    auto contains = reinterpret_cast<int64_t(*)(
        NQdb::TStringView, NQdb::TStringView)>(entry);
    auto reference = [](const std::string& str, const std::string& lit) {
        return qdb_like_contains(
            {reinterpret_cast<const uint8_t*>(str.data()),
                static_cast<int64_t>(str.size())},
            {reinterpret_cast<const uint8_t*>(lit.data()),
                static_cast<int64_t>(lit.size())});
    };

    for (const std::string lit : {"", "g", "ge", "google", "g-seventeen-bytes"}) {
        for (size_t size = 0; size <= 70; ++size) {
            // Decoys share the first and last literal byte with real matches.
            std::string miss(size, 'x');
            for (size_t i = 0; i < size; i += 3) {
                miss[i] = i % 2 ? 'e' : 'g';
            }
            EXPECT_EQ(contains(View(miss), View(lit)), reference(miss, lit))
                << "lit=" << lit << " size=" << size;
            for (size_t at = 0; at + lit.size() <= size; ++at) {
                std::string hit = miss;
                hit.replace(at, lit.size(), lit);
                EXPECT_EQ(contains(View(hit), View(lit)), 1)
                    << "lit=" << lit << " size=" << size << " at=" << at;
            }
        }
    }
}

TEST(QumirDbStringOps, CaseMappingRewritesUtf8Characters) {
    auto compile = [](const std::string& function, void*& entry) {
        auto library = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(),
            "(block (fun case_entry ((var arena <ptr i8>) (var str StringView)) -> StringView"
            " (block (return (call " + function + " arena str)))))");
        if (!library) {
            ADD_FAILURE() << library.error().ToString();
            return std::unique_ptr<NQumir::TLLVMRunner>();
        }
        NQumir::TLLVMRunnerOptions options;
        options.CoreInput = true;
        options.NativeCode = true;
        options.AllowOverloads = true;
        NQdb::NTest::ConfigureQumirDbSourceModule(options);
        auto runner = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes());
        auto program = NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(
            NQumir::TLocation{}, std::move(*library));
        NQdb::NTest::AddQumirDbUse(program);
        std::string error;
        entry = runner->CompileKernelAst(program, "case_entry", &error);
        EXPECT_NE(entry, nullptr) << error;
        return runner;
    };
    void* upperEntry = nullptr;
    auto upperRunner = compile("qdb_string_upper", upperEntry);
    ASSERT_NE(upperEntry, nullptr);
    void* lowerEntry = nullptr;
    auto lowerRunner = compile("qdb_string_lower", lowerEntry);
    ASSERT_NE(lowerEntry, nullptr);
    using TCaseFn = NQdb::TStringView(*)(void*, NQdb::TStringView);
    TStringArena arena;
    auto apply = [&](void* entry, const std::string& value) {
        const auto result = reinterpret_cast<TCaseFn>(entry)(&arena, View(value));
        return std::string(reinterpret_cast<const char*>(result.Data), result.Size);
    };
    auto upper = [&](const std::string& value) { return apply(upperEntry, value); };
    auto lower = [&](const std::string& value) { return apply(lowerEntry, value); };

    EXPECT_EQ(upper(""), "");
    EXPECT_EQ(upper(std::string("a\0b", 3)), std::string("A\0B", 3));
    EXPECT_EQ(upper("Привет, мир! Ёлка ёж"), "ПРИВЕТ, МИР! ЁЛКА ЁЖ");
    EXPECT_EQ(lower("Привет, МИР! ЁЛКА Ёж"), "привет, мир! ёлка ёж");
    EXPECT_EQ(upper("Tiếng Việt"), "TIẾNG VIỆT");
    // The result can be longer or shorter than the input: sharp s, dotted I.
    EXPECT_EQ(upper("straße"), "STRAẞE");
    EXPECT_EQ(lower("STRAẞE"), "straße");
    EXPECT_EQ(lower("İstanbul"), "istanbul");
    // Unmapped three- and four-byte characters (euro sign, Deseret) are kept.
    EXPECT_EQ(upper("€a\xf0\x90\x90\xa8"), "€A\xf0\x90\x90\xa8");
    // Bytes that are not UTF-8 are copied: a lone continuation byte (not the micro
    // sign U+00B5), lead bytes without their continuations, an overlong 'A'.
    EXPECT_EQ(upper("a\xb5" "b\xc3" "c\xe1\xba" "d\xc3"), "A\xb5" "B\xc3" "C\xe1\xba" "D\xc3");
    EXPECT_EQ(lower("\xe0\x81\x81"), "\xe0\x81\x81");
}

// Compiles a kernel entry that calls the case function qdb_string_upper or
// qdb_string_lower.
std::unique_ptr<NQumir::TLLVMRunner> CompileCaseFunction(const std::string& function, void*& entry) {
    auto library = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(),
        "(block (fun case_entry ((var arena <ptr i8>) (var str StringView)) -> StringView"
        " (block (return (call " + function + " arena str)))))");
    if (!library) {
        ADD_FAILURE() << library.error().ToString();
        return {};
    }
    NQumir::TLLVMRunnerOptions options;
    options.CoreInput = true;
    options.NativeCode = true;
    options.AllowOverloads = true;
    NQdb::NTest::ConfigureQumirDbSourceModule(options);
    auto runner = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes());
    auto program = NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(
        NQumir::TLocation{}, std::move(*library));
    NQdb::NTest::AddQumirDbUse(program);
    std::string error;
    entry = runner->CompileKernelAst(program, "case_entry", &error);
    EXPECT_NE(entry, nullptr) << error;
    return runner;
}

std::string ApplyCaseFunction(void* entry, TStringArena& arena, std::string_view value) {
    using TCaseFn = NQdb::TStringView(*)(void*, NQdb::TStringView);
    const NQdb::TStringView view{
        .Data = reinterpret_cast<uint8_t*>(const_cast<char*>(value.data())),
        .Size = static_cast<int64_t>(value.size()),
    };
    const auto result = reinterpret_cast<TCaseFn>(entry)(&arena, view);
    return std::string(reinterpret_cast<const char*>(result.Data), result.Size);
}

// A string maps as its pieces map one by one wherever they fall: in the blocks
// of 4, 8 and 16 bytes, across the edge of a block, in the last block, which
// overlaps the one before it, and in the loop over characters that a block
// falls back to.
TEST(QumirDbStringOps, CaseMappingAgreesAcrossBlocks) {
    void* upperEntry = nullptr;
    auto upperRunner = CompileCaseFunction("qdb_string_upper", upperEntry);
    ASSERT_NE(upperEntry, nullptr);
    void* lowerEntry = nullptr;
    auto lowerRunner = CompileCaseFunction("qdb_string_lower", lowerEntry);
    ASSERT_NE(lowerEntry, nullptr);

    struct TPiece {
        std::string Text;
        std::string Upper;
        std::string Lower;
    };
    // A piece never joins a neighbour into one character: a lead byte without
    // its continuation is followed by ASCII, and a continuation byte follows a
    // whole character.
    const std::vector<TPiece> pieces = {
        {"a", "A", "a"}, {"Z", "Z", "z"}, {"@", "@", "@"}, {"[", "[", "["}, {"`", "`", "`"},
        {"{", "{", "{"}, {std::string(1, '\0'), std::string(1, '\0'), std::string(1, '\0')},
        // Latin-1 Supplement and Latin Extended-A, with the characters that
        // change their length: sharp s, dotless i, dotted I, long s.
        {"é", "É", "é"}, {"É", "É", "é"}, {"÷", "÷", "÷"}, {"×", "×", "×"}, {"µ", "Μ", "µ"},
        {"ÿ", "Ÿ", "ÿ"}, {"ß", "ẞ", "ß"}, {"ā", "Ā", "ā"}, {"Ł", "Ł", "ł"}, {"ŉ", "ŉ", "ŉ"},
        {"ı", "I", "ı"}, {"İ", "İ", "i"}, {"ſ", "S", "ſ"}, {"Ÿ", "Ÿ", "ÿ"},
        // Greek and Cyrillic.
        {"α", "Α", "α"}, {"Ω", "Ω", "ω"}, {"ς", "Σ", "ς"}, {"ά", "Ά", "ά"}, {"ώ", "Ώ", "ώ"},
        {"ΐ", "ΐ", "ΐ"}, {"я", "Я", "я"}, {"Ё", "Ё", "ё"}, {"ґ", "Ґ", "ґ"}, {"Ӏ", "Ӏ", "ӏ"},
        {"ӏ", "Ӏ", "ӏ"}, {"ԯ", "Ԯ", "ԯ"},
        // Latin Extended Additional, and characters that keep their case:
        // Armenian, Georgian, Greek Extended, euro sign, fullwidth A, an emoji.
        {"ạ", "Ạ", "ạ"}, {"ẞ", "ẞ", "ß"}, {"ẛ", "Ṡ", "ẛ"}, {"Ա", "Ա", "Ա"}, {"ა", "ა", "ა"},
        {"ἀ", "ἀ", "ἀ"}, {"€", "€", "€"}, {"Ａ", "Ａ", "Ａ"},
        {"\xf0\x9f\x98\x80", "\xf0\x9f\x98\x80", "\xf0\x9f\x98\x80"},
        // Bytes that are not UTF-8.
        {"\x80", "\x80", "\x80"}, {"\xbf", "\xbf", "\xbf"}, {"\xff", "\xff", "\xff"},
        {"\xc3" "z", "\xc3" "Z", "\xc3" "z"}, {"\xd1!", "\xd1!", "\xd1!"},
        {"\xe1\xba!", "\xe1\xba!", "\xe1\xba!"}, {"\xe0\x81\x81", "\xe0\x81\x81", "\xe0\x81\x81"},
        {"\xc0\x80", "\xc0\x80", "\xc0\x80"},
    };
    const std::vector<TPiece> fillers = {{"q", "Q", "q"}, {"W", "W", "w"}, {"ж", "Ж", "ж"}, {"Λ", "Λ", "λ"}};

    TStringArena arena;
    // The text starts at an offset into a buffer, so that blocks fall at
    // every alignment.
    auto check = [&](const std::vector<const TPiece*>& parts, size_t offset) {
        std::string buffer(offset, '#');
        std::string upper;
        std::string lower;
        for (const auto* part : parts) {
            buffer += part->Text;
            upper += part->Upper;
            lower += part->Lower;
        }
        const std::string_view text = std::string_view(buffer).substr(offset);
        EXPECT_EQ(ApplyCaseFunction(upperEntry, arena, text), upper) << testing::PrintToString(std::string(text));
        EXPECT_EQ(ApplyCaseFunction(lowerEntry, arena, text), lower) << testing::PrintToString(std::string(text));
    };

    // Every piece after 0 to 40 filler characters, alone and followed by more.
    for (const auto& piece : pieces) {
        for (const auto& filler : fillers) {
            for (size_t before = 0; before <= 40; ++before) {
                std::vector<const TPiece*> parts(before, &filler);
                parts.push_back(&piece);
                check(parts, before % 16);
                parts.insert(parts.end(), 20, &filler);
                check(parts, 0);
            }
        }
    }

    // A lead byte that ends the string is copied.
    const TPiece lead{"\xd0", "\xd0", "\xd0"};
    for (const auto& filler : fillers) {
        for (size_t before = 0; before <= 40; ++before) {
            std::vector<const TPiece*> parts(before, &filler);
            parts.push_back(&lead);
            check(parts, 0);
        }
    }

    // Random mixes of the pieces and fillers, 0 to 70 bytes long.
    std::vector<const TPiece*> all;
    for (const auto& piece : pieces) {
        all.push_back(&piece);
    }
    for (const auto& filler : fillers) {
        all.push_back(&filler);
        all.push_back(&filler);
    }
    uint64_t random = 1;
    auto next = [&random]() {
        random = random * 6364136223846793005ULL + 1442695040888963407ULL;
        return random >> 33;
    };
    for (size_t round = 0; round < 5000; ++round) {
        const size_t size = round % 71;
        std::vector<const TPiece*> parts;
        size_t bytes = 0;
        while (bytes < size) {
            parts.push_back(all[next() % all.size()]);
            bytes += parts.back()->Text.size();
        }
        check(parts, round % 16);
    }
}

// Hash value is an implementation detail, so check properties, not magic numbers.
TEST(QumirDbStringOps, HashIsDeterministicAndContentSensitive) {
    auto hash = qdb_string_hash_bytes;
    auto hashOf = [&](const std::string& s) {
        return hash(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    };

    const std::string empty;
    const std::string ascii = "foobar";
    const std::string prefix = "abc";
    const std::string longer = "abcd";
    const std::string utf8 = "\xD0\xBA\xD0\xBB\xD1\x8E\xD1\x87";
    const std::string embeddedZero("a\0b", 3);
    const std::string embeddedZeroDifferent("a\0c", 3);
    // Long enough to exercise the >16-byte XXH3 path.
    const std::string url = "https://example.com/path/to/resource?query=1";

    EXPECT_EQ(hashOf(empty), hashOf(""));
    EXPECT_EQ(hashOf(ascii), hashOf(ascii));

    EXPECT_NE(hashOf(empty), hashOf(ascii));
    EXPECT_NE(hashOf(prefix), hashOf(longer)) << "length must affect the hash";
    EXPECT_NE(hashOf(embeddedZero), hashOf(embeddedZeroDifferent))
        << "bytes after an embedded zero must not be dropped";
    EXPECT_NE(hashOf(prefix), hashOf(utf8));
    EXPECT_NE(hashOf(url), hashOf(url.substr(0, url.size() - 1)))
        << "the tail byte must count";

    // Same bytes, different alignment.
    for (int padding = 0; padding < 8; ++padding) {
        const std::string padded = std::string(padding, 'x') + url;
        auto padHash = hash(
            reinterpret_cast<const uint8_t*>(padded.data()) + padding,
            static_cast<int64_t>(url.size()));
        EXPECT_EQ(padHash, hashOf(url)) << "padding=" << padding;
    }
}

// The hash tables of a shuffle partition tag their keys by the top bits.
TEST(QumirDbStringOps, HashOfShortStringsVariesInItsTopBits) {
    for (const char* format : {"%03d", "%08d", "Clerk#%09d"}) {
        std::set<uint64_t> tops;
        for (int i = 0; i < 1000; ++i) {
            char text[32];
            const int size = std::snprintf(text, sizeof(text), format, i);
            tops.insert(static_cast<uint64_t>(qdb_string_hash_bytes(reinterpret_cast<const uint8_t*>(text), size)) >> 57);
        }
        EXPECT_GT(tops.size(), 100u) << format;
    }
}

TEST(QumirDbStringOps, EqualityUsesBytesAndLength) {
    void* entry = nullptr;
    auto runner = CompileStringOperation("qdb_string_equal_bytes", entry);
    ASSERT_NE(entry, nullptr);
    auto equal = reinterpret_cast<bool(*)(
        const uint8_t*, int64_t, const uint8_t*, int64_t)>(entry);

    const std::string prefix = "abc";
    const std::string longer = "abcd";
    const std::string same = "abc";
    const std::string embeddedZero("a\0b", 3);
    const std::string embeddedZeroDifferent("a\0c", 3);
    EXPECT_TRUE(equal(
        reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size(),
        reinterpret_cast<const uint8_t*>(same.data()), same.size()));
    EXPECT_FALSE(equal(
        reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size(),
        reinterpret_cast<const uint8_t*>(longer.data()), longer.size()));
    EXPECT_FALSE(equal(
        reinterpret_cast<const uint8_t*>(embeddedZero.data()), embeddedZero.size(),
        reinterpret_cast<const uint8_t*>(embeddedZeroDifferent.data()),
        embeddedZeroDifferent.size()));
}

TEST(QumirDbStringOps, CompareIsUnsignedByteLexicographic) {
    void* entry = nullptr;
    auto runner = CompileStringOperation("qdb_string_compare_bytes", entry);
    ASSERT_NE(entry, nullptr);
    auto compare = reinterpret_cast<int64_t(*)(
        const uint8_t*, int64_t, const uint8_t*, int64_t)>(entry);

    const std::string prefix = "abc";
    const std::string longer = "abcd";
    const std::string highByte("\xC3\xA9", 2);
    const std::string ascii = "z";
    EXPECT_EQ(compare(
        reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size(),
        reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size()), 0);
    EXPECT_LT(compare(
        reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size(),
        reinterpret_cast<const uint8_t*>(longer.data()), longer.size()), 0);
    EXPECT_GT(compare(
        reinterpret_cast<const uint8_t*>(longer.data()), longer.size(),
        reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size()), 0);
    EXPECT_GT(compare(
        reinterpret_cast<const uint8_t*>(highByte.data()), highByte.size(),
        reinterpret_cast<const uint8_t*>(ascii.data()), ascii.size()), 0);
}

TEST(QumirDbStringOps, CopyPreservesEmbeddedZero) {
    void* entry = nullptr;
    auto runner = CompileStringOperation("qdb_string_copy_bytes", entry);
    ASSERT_NE(entry, nullptr);
    auto copy = reinterpret_cast<int64_t(*)(uint8_t*, const uint8_t*, int64_t)>(entry);

    const std::array<uint8_t, 4> source = {'a', 0, 'b', 0xff};
    std::array<uint8_t, 4> destination{};
    EXPECT_EQ(copy(destination.data(), source.data(), source.size()), source.size());
    EXPECT_EQ(destination, source);
}

TEST(QumirDbStringOps, ViewAndOwnedOverloadsShareContract) {
    void* hashViewEntry = nullptr;
    auto hashViewRunner = CompileStringOperation(
        "aggregation_string_hash_view", hashViewEntry);
    ASSERT_NE(hashViewEntry, nullptr);

    const std::string value("same\0bytes", 10);
    auto view = View(value);
    NQdb::TOwnedString owned{.Data = view.Data, .Size = view.Size};
    auto hashView = reinterpret_cast<int64_t(*)(NQdb::TStringView)>(hashViewEntry);
    const int64_t viewHash = hashView(view);

    void* hashOwnedEntry = nullptr;
    auto hashOwnedRunner = CompileStringOperation(
        "aggregation_string_hash_owned", hashOwnedEntry);
    ASSERT_NE(hashOwnedEntry, nullptr);
    auto hashOwned = reinterpret_cast<int64_t(*)(NQdb::TOwnedString)>(hashOwnedEntry);
    EXPECT_EQ(hashOwned(owned), viewHash);

    void* equalEntry = nullptr;
    auto equalRunner = CompileStringOperation(
        "aggregation_string_equal_view_owned", equalEntry);
    ASSERT_NE(equalEntry, nullptr);
    auto equal = reinterpret_cast<bool(*)(NQdb::TStringView, NQdb::TOwnedString)>(
        equalEntry);
    EXPECT_TRUE(equal(view, owned));
}

TEST(QumirDbStringOps, SqlLikeMatchesSqlWildcards) {
    void* likeEntry = (void*)qdb_string_view_sql_like;
    ASSERT_NE(likeEntry, nullptr);

    auto like = reinterpret_cast<int64_t(*)(NQdb::TStringView, NQdb::TStringView)>(
        likeEntry);

    const std::string value("same\0bytes", 10);
    auto view = View(value);

    EXPECT_EQ(like(view, View("same%")), 1);
    EXPECT_EQ(like(view, View("same_bytes")), 1);
    EXPECT_EQ(like(view, View("%bytes")), 1);
    EXPECT_EQ(like(view, View("%bytez")), 0);
    EXPECT_EQ(like(view, View("same%xxx")), 0);

    EXPECT_EQ(like(view, View("same")), 0);
    EXPECT_EQ(like(view, View("same_bytes_")), 0);
    EXPECT_EQ(like(view, View("same%xxx")), 0);
}

TEST(QumirDbStringOps, SqlLikeHandlesEmptyAndPercentOnlyPatterns) {
    void* likeEntry = (void*)qdb_string_view_sql_like;
    ASSERT_NE(likeEntry, nullptr);

    auto like = reinterpret_cast<int64_t(*)(NQdb::TStringView, NQdb::TStringView)>(
        likeEntry);

    EXPECT_EQ(like(View(""), View("")), 1);
    EXPECT_EQ(like(View("abc"), View("%")), 1);
    EXPECT_EQ(like(View(""), View("%")), 1);
    EXPECT_EQ(like(View("abc"), View("%%")), 1);
    EXPECT_EQ(like(View("abc"), View("")), 0);
}

TEST(QumirDbStringOps, SqlLikeBacktracksOverPercent) {
    void* likeEntry = (void*)qdb_string_view_sql_like;
    ASSERT_NE(likeEntry, nullptr);

    auto like = reinterpret_cast<int64_t(*)(NQdb::TStringView, NQdb::TStringView)>(
        likeEntry);

    EXPECT_EQ(like(View("abbbc"), View("a%c")), 1);
    EXPECT_EQ(like(View("abbbc"), View("a%b%c")), 1);
    EXPECT_EQ(like(View("abbbc"), View("a%bc")), 1);
    EXPECT_EQ(like(View("abbbc"), View("a%d")), 0);
    EXPECT_EQ(like(View("abc"), View("%_c")), 1);
    EXPECT_EQ(like(View("bbbababa"), View("%aba")), 1);
    EXPECT_EQ(like(View("aaxc"), View("%a_c")), 1);
    EXPECT_EQ(like(View("aabxabyc"), View("%a_b%c")), 1);
    EXPECT_EQ(like(View("aabxabyc"), View("%a_b%d")), 0);
    EXPECT_EQ(like(View("aabxabyc"), View("%a_b%_c")), 1);
    EXPECT_EQ(like(View("xaybxbxb"), View("%a_b")), 0);
    EXPECT_EQ(like(View("xaybxabb"), View("%a_b")), 1);
    EXPECT_EQ(like(View("mississippi"), View("m%iss%ppi")), 1);
}

TEST(DateYear, KnownDates) {
    // 1970-01-01 = day 0
    EXPECT_EQ(qdb_date_year(0), 1970);
    // 1995-01-01 = 9131 days (used in TPC-H Q7/Q8/Q9)
    EXPECT_EQ(qdb_date_year(9131), 1995);
    // 1996-12-31 = 9861 days
    EXPECT_EQ(qdb_date_year(9861), 1996);
    // 1998-12-01 (approximate Q1 upper bound area)
    EXPECT_EQ(qdb_date_year(10471), 1998);
    // 2000-01-01 (leap year boundary)
    EXPECT_EQ(qdb_date_year(10957), 2000);
    // Negative: 1969-12-31 = -1
    EXPECT_EQ(qdb_date_year(-1), 1969);
}

} // namespace

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer initializer;
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
