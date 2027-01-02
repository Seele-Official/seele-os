#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "util/fixed_string.h"
#include "util/format.h"
#include "util/path.h"
#include <gtest/gtest.h>

namespace {

// ---------------------------------------------------------------------------
// Compile-time type & constexpr verification
// ---------------------------------------------------------------------------

static_assert(std::forward_iterator<PathView::Iterator>);
static_assert(std::is_convertible_v<BasicPath<64>, PathView>);
static_assert(std::is_convertible_v<BasicPath<64>, std::string_view>);
static_assert(std::is_convertible_v<FixedString<64>, PathView>);
static_assert(!std::is_convertible_v<std::filesystem::path, PathView>);
static_assert(!std::is_constructible_v<PathView, std::filesystem::path>);
static_assert(!std::is_constructible_v<PathView, std::nullptr_t>);
static_assert(Path::CAPACITY == DEFAULT_PATH_CAPACITY);
static_assert(Path::CAPACITY == 256);

static_assert(PathView{"/a/b.txt"}.is_absolute());
static_assert(!PathView{"/a/b.txt"}.is_relative());
static_assert(PathView{"a/b.txt"}.is_relative());
static_assert(!PathView{""}.is_absolute());
static_assert(PathView{""}.is_relative());
static_assert(PathView{"/a"}.has_slash());
static_assert(PathView{"a/b"}.has_slash());
static_assert(PathView{"a/"}.has_slash());
static_assert(!PathView{"toolbox"}.has_slash());
static_assert(!PathView{""}.has_slash());
static_assert(PathView::is_valid_segment("hello"));
static_assert(!PathView::is_valid_segment(""));
static_assert(!PathView::is_valid_segment("."));
static_assert(!PathView::is_valid_segment(".."));
static_assert(!PathView::is_valid_segment("a/b"));
static_assert(!PathView::is_valid_segment("abcd", 3));
static_assert(PathView::is_valid_segment("abc", 3));

static_assert(PathView{"/a/b.txt"}.root_directory() == "/");
static_assert(PathView{"///a/b.txt"}.relative_path() == "a/b.txt");
static_assert(PathView{"/"}.parent_path() == "/");
static_assert(PathView{"/"}.filename() == "");
static_assert(PathView{"/foo"}.parent_path() == "/");
static_assert(PathView{"/foo"}.filename() == "foo");
static_assert(PathView{"/a/b"}.parent_path() == "/a");
static_assert(PathView{"/a/b"}.filename() == "b");
static_assert(PathView{"a/b/"}.parent_path() == "a/b");
static_assert(PathView{"a/b/"}.filename() == "");
static_assert(PathView{"///"}.without_trailing_slashes() == "/");
static_assert(PathView{"/a/b///"}.without_trailing_slashes() == "/a/b");
static_assert(PathView{"archive.tar.gz"}.stem() == "archive.tar");
static_assert(PathView{"archive.tar.gz"}.extension() == ".gz");
static_assert(PathView{".hidden"}.stem() == ".hidden");
static_assert(PathView{".hidden"}.extension() == "");
static_assert(PathView{".hidden.txt"}.stem() == ".hidden");
static_assert(PathView{".hidden.txt"}.extension() == ".txt");
static_assert(PathView{".."}.stem() == "..");
static_assert(PathView{".."}.extension() == "");

constexpr bool constexpr_smoke() noexcept {
    // Iteration & segments.
    const PathView pv{"///usr//bin/sh/"};
    std::size_t comp_count = 0;
    for(std::string_view c: pv) {
        if(comp_count == 0 && c != "/") {
            return false;
        }
        if(comp_count == 1 && c != "usr") {
            return false;
        }
        if(comp_count == 2 && c != "bin") {
            return false;
        }
        if(comp_count == 3 && c != "sh") {
            return false;
        }
        ++comp_count;
    }
    if(comp_count != 4) {
        return false;
    }

    std::size_t seg_count = 0;
    for(std::string_view s: pv.segments()) {
        if(seg_count == 0 && s != "usr") {
            return false;
        }
        ++seg_count;
    }
    if(seg_count != 3) {
        return false;
    }

    // Containment & equality.
    if(!PathView{"/a/b"}.is_subpath_of("/a") || !PathView{"/a/b"}.is_strict_subpath_of("/a")) {
        return false;
    }
    if(!PathView{"/a"}.is_subpath_of("/a") || PathView{"/a"}.is_strict_subpath_of("/a")) {
        return false;
    }
    if(PathView{"/ab"}.is_subpath_of("/a")) {
        return false;
    }
    if(!PathView{"/A/B"}.equals("/a/b", true) || PathView{"/A/B"}.equals("/a/b", false)) {
        return false;
    }

    // BasicPath operations.
    auto p = BasicPath<64>::from("/a/b");
    if(!p || *p != "/a/b" || *p != PathView{"/a/b"} || *p != std::string_view{"/a/b"}) {
        return false;
    }
    if(!p->append("c/d") || *p != "/a/b/c/d") {
        return false;
    }
    p->remove_filename();
    if(*p != "/a/b/c/") {
        return false;
    }
    if(!p->replace_filename("e.txt") || *p != "/a/b/c/e.txt") {
        return false;
    }

    const auto child = BasicPath<64>{"/a"}.join_child("b");
    if(!child || *child != "/a/b") {
        return false;
    }

    const auto norm = BasicPath<64>{"/a/b/../c/./"}.lexically_normal();
    if(!norm || *norm != "/a/c") {
        return false;
    }

    const auto resolved = BasicPath<64>::resolve("/a/b", "../x/./y");
    if(!resolved || *resolved != "/a/x/y") {
        return false;
    }

    const auto rel = PathView{"/a/b/c"}.lexically_relative<64>("/a/d");
    if(!rel || *rel != "../b/c") {
        return false;
    }

    // Cross-capacity BasicPath equality.
    const BasicPath<16> small{"/a/b"};
    const BasicPath<64> large{"/a/b"};
    if(!(small == large)) {
        return false;
    }

    return true;
}

static_assert(constexpr_smoke());

class StringSink final : public FormatSink {
public:
    void write(std::string_view text) noexcept override {
        output.append(text.data(), text.size());
    }

    std::string output;
};

std::vector<std::string> collect_components(PathView pv) {
    std::vector<std::string> out;
    for(std::string_view c: pv) {
        out.emplace_back(c);
    }
    return out;
}

std::vector<std::string> collect_segments(PathView pv) {
    std::vector<std::string> out;
    for(std::string_view s: pv.segments()) {
        out.emplace_back(s);
    }
    return out;
}

// ---------------------------------------------------------------------------
// PathView decomposition & iteration
// ---------------------------------------------------------------------------

TEST(PathViewTest, ConstructionAndAccessors) {
    const PathView empty_pv{};
    EXPECT_TRUE(empty_pv.empty());
    EXPECT_EQ(empty_pv.size(), std::size_t{0});
    EXPECT_EQ(empty_pv.view(), "");
    EXPECT_EQ(empty_pv.string(), "");

    const char* null_ptr = nullptr;
    const PathView from_null{null_ptr};
    EXPECT_TRUE(from_null.empty());

    const FixedString<32> fs{"/etc/conf"};
    const PathView from_fixed = fs;
    EXPECT_EQ(from_fixed, "/etc/conf");

    const Path owning{"/var/log"};
    const PathView from_owning = owning;
    EXPECT_EQ(from_owning, "/var/log");
    EXPECT_EQ(static_cast<std::string_view>(from_owning), "/var/log");
}

TEST(PathViewTest, DecompositionRootParentFilename) {
    EXPECT_EQ(PathView{""}.parent_path(), "");
    EXPECT_EQ(PathView{""}.filename(), "");
    EXPECT_FALSE(PathView{""}.has_root_directory());
    EXPECT_FALSE(PathView{""}.has_relative_path());
    EXPECT_FALSE(PathView{""}.has_parent_path());
    EXPECT_FALSE(PathView{""}.has_filename());

    EXPECT_EQ(PathView{"/"}.root_directory(), "/");
    EXPECT_EQ(PathView{"/"}.relative_path(), "");
    EXPECT_TRUE(PathView{"/"}.has_root_directory());
    EXPECT_FALSE(PathView{"/"}.has_relative_path());
    EXPECT_EQ(PathView{"/"}.parent_path(), "/");
    EXPECT_TRUE(PathView{"/"}.has_parent_path());
    EXPECT_EQ(PathView{"/"}.filename(), "");
    EXPECT_FALSE(PathView{"/"}.has_filename());

    EXPECT_EQ(PathView{"///"}.root_directory(), "/");
    EXPECT_EQ(PathView{"///"}.relative_path(), "");
    EXPECT_EQ(PathView{"///"}.parent_path(), "/");
    EXPECT_EQ(PathView{"///"}.filename(), "");
    EXPECT_EQ(PathView{"///"}.without_trailing_slashes(), "/");

    EXPECT_EQ(PathView{"/foo"}.parent_path(), "/");
    EXPECT_EQ(PathView{"/foo"}.filename(), "foo");

    EXPECT_EQ(PathView{"///foo"}.parent_path(), "/");
    EXPECT_EQ(PathView{"///foo"}.filename(), "foo");

    EXPECT_EQ(PathView{"/a/b"}.parent_path(), "/a");
    EXPECT_EQ(PathView{"/a/b"}.filename(), "b");

    EXPECT_EQ(PathView{"/a//b"}.parent_path(), "/a");
    EXPECT_EQ(PathView{"/a//b"}.filename(), "b");

    EXPECT_EQ(PathView{"foo"}.parent_path(), "");
    EXPECT_FALSE(PathView{"foo"}.has_parent_path());
    EXPECT_EQ(PathView{"foo"}.filename(), "foo");

    EXPECT_EQ(PathView{"a/b"}.parent_path(), "a");
    EXPECT_EQ(PathView{"a/b"}.filename(), "b");

    EXPECT_EQ(PathView{"a/b/"}.parent_path(), "a/b");
    EXPECT_EQ(PathView{"a/b/"}.filename(), "");
    EXPECT_EQ(PathView{"a/b/"}.without_trailing_slashes().parent_path(), "a");
    EXPECT_EQ(PathView{"a/b/"}.without_trailing_slashes().filename(), "b");

    EXPECT_EQ(PathView{"/a/b///"}.parent_path(), "/a/b");
    EXPECT_EQ(PathView{"/a/b///"}.filename(), "");
    EXPECT_EQ(PathView{"/a/b///"}.without_trailing_slashes().parent_path(), "/a");
    EXPECT_EQ(PathView{"/a/b///"}.without_trailing_slashes().filename(), "b");
}

TEST(PathViewTest, StemAndExtension) {
    struct Case {
        std::string_view path;
        std::string_view stem;
        std::string_view ext;
    };

    const std::array<Case, 12> cases = {
        {
         {"", "", ""},
         {"/", "", ""},
         {".", ".", ""},
         {"..", "..", ""},
         {"...", "..", "."},
         {".hidden", ".hidden", ""},
         {".hidden.txt", ".hidden", ".txt"},
         {"/dir/.hidden", ".hidden", ""},
         {"/dir.d/file", "file", ""},
         {"file.txt", "file", ".txt"},
         {"archive.tar.gz", "archive.tar", ".gz"},
         {"foo.", "foo", "."},
         }
    };

    for(const Case& c: cases) {
        const PathView pv{c.path};
        EXPECT_EQ(pv.stem(), c.stem) << c.path;
        EXPECT_EQ(pv.extension(), c.ext) << c.path;
        EXPECT_EQ(pv.has_stem(), !c.stem.empty()) << c.path;
        EXPECT_EQ(pv.has_extension(), !c.ext.empty()) << c.path;
    }
}

TEST(PathViewTest, ComponentAndSegmentIteration) {
    EXPECT_EQ(collect_components(""), (std::vector<std::string>{}));
    EXPECT_EQ(collect_segments(""), (std::vector<std::string>{}));

    EXPECT_EQ(collect_components("/"), (std::vector<std::string>{"/"}));
    EXPECT_EQ(collect_segments("/"), (std::vector<std::string>{}));
    EXPECT_TRUE(PathView{"/"}.segments().empty());

    EXPECT_EQ(collect_components("///"), (std::vector<std::string>{"/"}));
    EXPECT_EQ(collect_segments("///"), (std::vector<std::string>{}));

    EXPECT_EQ(collect_components("/a/b/c"), (std::vector<std::string>{"/", "a", "b", "c"}));
    EXPECT_EQ(collect_segments("/a/b/c"), (std::vector<std::string>{"a", "b", "c"}));

    EXPECT_EQ(collect_components("///a//b///c/"), (std::vector<std::string>{"/", "a", "b", "c"}));
    EXPECT_EQ(collect_segments("///a//b///c/"), (std::vector<std::string>{"a", "b", "c"}));

    EXPECT_EQ(collect_components("a/b/"), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(collect_segments("a/b/"), (std::vector<std::string>{"a", "b"}));
}

TEST(PathViewTest, DotDotEqualitySubpathAndRelative) {
    EXPECT_FALSE(PathView{""}.has_dotdot());
    EXPECT_FALSE(PathView{"."}.has_dotdot());
    EXPECT_FALSE(PathView{"a/..b/c"}.has_dotdot());
    EXPECT_FALSE(PathView{"foo.."}.has_dotdot());
    EXPECT_TRUE(PathView{".."}.has_dotdot());
    EXPECT_TRUE(PathView{"/.."}.has_dotdot());
    EXPECT_TRUE(PathView{"a/../b"}.has_dotdot());
    EXPECT_TRUE(PathView{"a/b/.."}.has_dotdot());

    EXPECT_TRUE(PathView{"/Foo/Bar"}.equals("/Foo/Bar"));
    EXPECT_FALSE(PathView{"/Foo/Bar"}.equals("/foo/bar"));
    EXPECT_TRUE(PathView{"/Foo/Bar"}.equals("/foo/bar", true));
    EXPECT_FALSE(PathView{"/Foo/Bar"}.equals("/foo/baz", true));

    // Subpath & strict subpath (case-sensitive).
    EXPECT_TRUE(PathView{"/a/b"}.is_subpath_of("/a"));
    EXPECT_TRUE(PathView{"/a/b"}.is_strict_subpath_of("/a"));
    EXPECT_TRUE(PathView{"/a"}.is_subpath_of("/a"));
    EXPECT_FALSE(PathView{"/a"}.is_strict_subpath_of("/a"));
    EXPECT_FALSE(PathView{"/ab"}.is_subpath_of("/a"));
    EXPECT_FALSE(PathView{"/ab"}.is_strict_subpath_of("/a"));
    EXPECT_TRUE(PathView{"/"}.is_subpath_of("/"));
    EXPECT_FALSE(PathView{"/"}.is_strict_subpath_of("/"));
    EXPECT_TRUE(PathView{"///"}.is_subpath_of("/"));
    EXPECT_FALSE(PathView{"///"}.is_strict_subpath_of("/"));
    EXPECT_TRUE(PathView{"/dev"}.is_subpath_of("/"));
    EXPECT_TRUE(PathView{"/dev"}.is_strict_subpath_of("/"));
    EXPECT_FALSE(PathView{"/a/"}.is_strict_subpath_of("/a"));
    EXPECT_FALSE(PathView{"a/b"}.is_subpath_of("/"));
    EXPECT_FALSE(PathView{"/a/b"}.is_subpath_of("a"));
    EXPECT_FALSE(PathView{""}.is_subpath_of("/"));
    EXPECT_FALSE(PathView{"/a"}.is_subpath_of(""));
    EXPECT_TRUE(PathView{"a/b/c"}.is_subpath_of("a/b"));
    EXPECT_TRUE(PathView{"a/b/c"}.is_strict_subpath_of("a/b"));

    // Case-insensitive subpath.
    EXPECT_FALSE(PathView{"/BOOT/EFI"}.is_subpath_of("/boot"));
    EXPECT_TRUE(PathView{"/BOOT/EFI"}.is_subpath_of("/boot", true));
    EXPECT_TRUE(PathView{"/BOOT/EFI"}.is_strict_subpath_of("/boot", true));
    EXPECT_TRUE(PathView{"/BOOT"}.is_subpath_of("/boot", true));
    EXPECT_FALSE(PathView{"/BOOT"}.is_strict_subpath_of("/boot", true));
    EXPECT_FALSE(PathView{"/BOOT2"}.is_subpath_of("/boot", true));

    // lexically_relative.
    EXPECT_EQ(PathView{"/a/b/c"}.lexically_relative("/a"), Path{"b/c"});
    EXPECT_EQ(PathView{"/a/b/c"}.lexically_relative("/a/b/c"), Path{"."});
    EXPECT_EQ(PathView{"/a/b"}.lexically_relative("/a/b/c/d"), Path{"../.."});
    EXPECT_EQ(PathView{"/a/d"}.lexically_relative("/a/b/c"), Path{"../../d"});
    EXPECT_EQ(PathView{"/a/b"}.lexically_relative("/"), Path{"a/b"});
    EXPECT_EQ(PathView{"/"}.lexically_relative("/a/b"), Path{"../.."});
    EXPECT_EQ(PathView{"/"}.lexically_relative("/"), Path{"."});
    EXPECT_EQ(PathView{"/A/B/C"}.lexically_relative("/a/b", true), Path{"C"});
    EXPECT_EQ(PathView{"/A/B/C"}.lexically_relative("/a/b", false), Path{"../../A/B/C"});
    EXPECT_EQ(PathView{"a/b/c"}.lexically_relative("a/d"), Path{"../b/c"});
    EXPECT_FALSE(PathView{"/a/b"}.lexically_relative("a/b").has_value());
    EXPECT_FALSE(PathView{"a/b"}.lexically_relative("/a/b").has_value());
    EXPECT_FALSE(PathView{""}.lexically_relative("/a").has_value());
    EXPECT_FALSE(PathView{"/a/b"}.lexically_relative("/a/b/..").has_value());
    EXPECT_FALSE(PathView{"/a/b/c"}.lexically_relative("/a/b/..").has_value());
    EXPECT_EQ(PathView{"/a/b"}.lexically_relative("/a/b/c/.."), Path{"."});
    // Capacity overflow returns nullopt.
    EXPECT_EQ(PathView{"/a"}.lexically_relative<1>("/a"), BasicPath<1>{"."});
    EXPECT_FALSE(PathView{"/a"}.lexically_relative<1>("/b").has_value());
    EXPECT_FALSE(PathView{"/a/b"}.lexically_relative<2>("/a/b/c/d").has_value());
}

// ---------------------------------------------------------------------------
// BasicPath composition, normalization, resolution, errors & host bridge
// ---------------------------------------------------------------------------

TEST(BasicPathTest, FromAndCapacity) {
    auto ok = BasicPath<4>::from("/a/b");
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, "/a/b");
    EXPECT_EQ(ok->size(), std::size_t{4});
    EXPECT_EQ(ok->capacity(), std::size_t{4});
    EXPECT_STREQ(ok->c_str(), "/a/b");

    const PathView pv{"/a/b"};
    const BasicPath<4> direct{pv};
    EXPECT_EQ(direct, "/a/b");
    EXPECT_TRUE(direct.has_slash());
    EXPECT_EQ(BasicPath<4>::from(pv).value(), "/a/b");

    auto too_long = BasicPath<4>::from("/a/bc");
    ASSERT_FALSE(too_long.has_value());
    EXPECT_EQ(too_long.error(), PathError::PathTooLong);

    std::string with_nul = "/a";
    with_nul.push_back('\0');
    with_nul.push_back('b');
    auto nul = BasicPath<16>::from(with_nul);
    ASSERT_FALSE(nul.has_value());
    EXPECT_EQ(nul.error(), PathError::EmbeddedNul);
}

TEST(BasicPathTest, BuildInPlaceAndSegmentValidation) {
    auto built = BasicPath<8>::build(4, [](std::span<char> dst) noexcept -> std::size_t {
        EXPECT_EQ(dst.size(), std::size_t{4});
        std::memcpy(dst.data(), "/tmp", 4);
        return 4;
    });
    ASSERT_TRUE(built.has_value());
    EXPECT_EQ(*built, "/tmp");
    EXPECT_STREQ(built->c_str(), "/tmp");

    bool called = false;
    auto too_long = BasicPath<4>::build(5, [&](std::span<char>) noexcept -> std::size_t {
        called = true;
        return 0;
    });
    ASSERT_FALSE(too_long.has_value());
    EXPECT_EQ(too_long.error(), PathError::PathTooLong);
    EXPECT_FALSE(called);

    auto with_nul = BasicPath<8>::build(3, [](std::span<char> dst) noexcept -> std::size_t {
        dst[0] = '/';
        dst[1] = '\0';
        dst[2] = 'a';
        return 3;
    });
    ASSERT_FALSE(with_nul.has_value());
    EXPECT_EQ(with_nul.error(), PathError::EmbeddedNul);

    EXPECT_TRUE(PathView::validate_segment("file.txt", 8).has_value());
    EXPECT_EQ(PathView::validate_segment("", 8).error(), PathError::Empty);
    EXPECT_EQ(PathView::validate_segment(".", 8).error(), PathError::InvalidName);
    EXPECT_EQ(PathView::validate_segment("..", 8).error(), PathError::InvalidName);
    EXPECT_EQ(PathView::validate_segment("a/b", 8).error(), PathError::InvalidName);
    EXPECT_EQ(PathView::validate_segment("toolong", 4).error(), PathError::SegmentTooLong);
    std::string seg_nul = "a";
    seg_nul.push_back('\0');
    EXPECT_EQ(PathView::validate_segment(seg_nul, 8).error(), PathError::EmbeddedNul);
}

TEST(BasicPathTest, JoinAppendRemoveAndReplaceFilename) {
    EXPECT_EQ(Path::join("/a", "b").value(), "/a/b");
    EXPECT_EQ(Path::join("/a/", "b").value(), "/a/b");
    EXPECT_EQ(Path::join("/", "b").value(), "/b");
    EXPECT_EQ(Path::join("/a", "/b").value(), "/b");
    EXPECT_EQ(Path::join("", "b").value(), "b");
    EXPECT_EQ(Path::join("", "/b").value(), "/b");
    EXPECT_EQ(Path::join("/a", "").value(), "/a");
    EXPECT_EQ(Path::join("a", "b/c").value(), "a/b/c");

    BasicPath<6> p{"/a"};
    ASSERT_TRUE(p.append("bc").has_value());
    EXPECT_EQ(p, "/a/bc");
    // Overflow leaves `p` intact.
    auto overflow = p.append("de");
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error(), PathError::PathTooLong);
    EXPECT_EQ(p, "/a/bc");

    // remove_filename / replace_filename.
    p.remove_filename();
    EXPECT_EQ(p, "/a/");
    ASSERT_TRUE(p.replace_filename("xy").has_value());
    EXPECT_EQ(p, "/a/xy");

    auto rep_overflow = p.replace_filename("12345");
    ASSERT_FALSE(rep_overflow.has_value());
    EXPECT_EQ(rep_overflow.error(), PathError::PathTooLong);
    EXPECT_EQ(p, "/a/xy");

    BasicPath<16> root{"/"};
    ASSERT_TRUE(root.replace_filename("bar").has_value());
    EXPECT_EQ(root, "/bar");

    BasicPath<16> bare{"foo"};
    ASSERT_TRUE(bare.replace_filename("bar").has_value());
    EXPECT_EQ(bare, "bar");

    BasicPath<16> trailing{"/a/"};
    ASSERT_TRUE(trailing.replace_filename("bar").has_value());
    EXPECT_EQ(trailing, "/a/bar");

    std::string nul = "a";
    nul.push_back('\0');
    EXPECT_EQ(p.append(nul).error(), PathError::EmbeddedNul);
    EXPECT_EQ(p, "/a/xy");
}

TEST(BasicPathTest, JoinChildStrictValidation) {
    EXPECT_EQ(Path{"/"}.join_child("foo").value(), "/foo");
    EXPECT_EQ(Path{"/a"}.join_child("foo").value(), "/a/foo");
    EXPECT_EQ(Path{"/a/"}.join_child("foo").value(), "/a/foo");
    EXPECT_EQ(Path{""}.join_child("foo").value(), "foo");

    EXPECT_EQ(Path{"/a"}.join_child("").error(), PathError::Empty);
    EXPECT_EQ(Path{"/a"}.join_child(".").error(), PathError::InvalidName);
    EXPECT_EQ(Path{"/a"}.join_child("..").error(), PathError::InvalidName);
    EXPECT_EQ(Path{"/a"}.join_child("b/c").error(), PathError::InvalidName);
    EXPECT_EQ(Path{"/a"}.join_child("/b").error(), PathError::InvalidName);

    std::string nul = "a";
    nul.push_back('\0');
    nul.push_back('b');
    EXPECT_EQ(Path{"/a"}.join_child(nul).error(), PathError::EmbeddedNul);

    EXPECT_EQ(Path{"/a"}.join_child("abcdef", 4).error(), PathError::SegmentTooLong);
    EXPECT_EQ(BasicPath<6>{"/abc"}.join_child("de", 4).error(), PathError::PathTooLong);
    EXPECT_EQ(BasicPath<6>{"/abc"}.join_child("d", 4).value(), "/abc/d");
}

TEST(BasicPathTest, LexicallyNormal) {
    EXPECT_EQ(Path{""}.lexically_normal().value(), "");
    EXPECT_EQ(Path{"/"}.lexically_normal().value(), "/");
    EXPECT_EQ(Path{"///"}.lexically_normal().value(), "/");
    EXPECT_EQ(Path{"/."}.lexically_normal().value(), "/");
    EXPECT_EQ(Path{"/.."}.lexically_normal().value(), "/");
    EXPECT_EQ(Path{"/a/b/../c/"}.lexically_normal().value(), "/a/c");
    EXPECT_EQ(Path{"/a/../../c"}.lexically_normal().value(), "/c");
    EXPECT_EQ(Path{"."}.lexically_normal().value(), ".");
    EXPECT_EQ(Path{"././"}.lexically_normal().value(), ".");
    EXPECT_EQ(Path{"a/.."}.lexically_normal().value(), ".");
    EXPECT_EQ(Path{"a/../.."}.lexically_normal().value(), "..");
    EXPECT_EQ(Path{"../a/.."}.lexically_normal().value(), "..");
    EXPECT_EQ(Path{"../../a/b/../c/"}.lexically_normal().value(), "../../a/c");
    EXPECT_EQ(Path{"./a//b/./c/"}.lexically_normal().value(), "a/b/c");

    EXPECT_EQ(Path{"/abcdef"}.lexically_normal(4).error(), PathError::SegmentTooLong);
}

TEST(BasicPathTest, ResolveAbsoluteAndErrors) {
    EXPECT_EQ(Path::resolve("/", "/").value(), "/");
    EXPECT_EQ(Path::resolve("/", "///a//b/./c/").value(), "/a/b/c");
    EXPECT_EQ(Path::resolve("/a/b", "c/d").value(), "/a/b/c/d");
    EXPECT_EQ(Path::resolve("/a/b", "../x").value(), "/a/x");
    EXPECT_EQ(Path::resolve("/a/b", "../../../../z").value(), "/z");
    EXPECT_EQ(Path::resolve("/a/b", "/abs/./path/..").value(), "/abs");
    EXPECT_EQ(Path::resolve("/a", ".").value(), "/a");
    EXPECT_EQ(Path::resolve("/", "..").value(), "/");

    EXPECT_EQ(Path::resolve("/", "").error(), PathError::Empty);

    std::string nul = "/a";
    nul.push_back('\0');
    nul.push_back('b');
    EXPECT_EQ(Path::resolve("/", nul).error(), PathError::EmbeddedNul);

    EXPECT_EQ(Path::resolve("/", "/abcde", 4).error(), PathError::SegmentTooLong);
    EXPECT_EQ(BasicPath<7>::resolve("/abc", "def", 6).error(), PathError::PathTooLong);
    EXPECT_EQ(BasicPath<7>::resolve("/abc", "de", 6).value(), "/abc/de");
    // Exact boundary: base len 6 ("/a/bcd") + "../ef" pops "bcd" and fits in 6 ("/a/ef").
    EXPECT_EQ(BasicPath<6>::resolve("/a/bcd", "../ef", 6).value(), "/a/ef");
}

TEST(BasicPathTest, StdFilesystemRoundTrip) {
    const std::filesystem::path std_p{"/boot/efi/seele.elf"};
    const auto p = Path::from_std_path(std_p);
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(*p, "/boot/efi/seele.elf");
    EXPECT_EQ(p->to_std_path(), std_p);

    const auto empty = Path::from_std_path(std::filesystem::path{});
    ASSERT_TRUE(empty.has_value());
    EXPECT_TRUE(empty->empty());
    EXPECT_TRUE(empty->to_std_path().empty());

    const auto too_long = BasicPath<4>::from_std_path(std::filesystem::path{"/abcdef"});
    ASSERT_FALSE(too_long.has_value());
    EXPECT_EQ(too_long.error(), PathError::PathTooLong);
}

TEST(BasicPathTest, FormatterSupport) {
    StringSink sink;
    const PathView pv{"/dev/uart0"};
    const Path p{"/bin/sh"};
    format_to(sink, "view={}, path={:>10}", pv, p);
    EXPECT_EQ(sink.output, "view=/dev/uart0, path=   /bin/sh");

    // Verify std::string comparisons on host are unambiguous.
    const std::string expected_pv{"/dev/uart0"};
    const std::string expected_p{"/bin/sh"};
    EXPECT_EQ(pv, expected_pv);
    EXPECT_EQ(p, expected_p);
}

}  // namespace
