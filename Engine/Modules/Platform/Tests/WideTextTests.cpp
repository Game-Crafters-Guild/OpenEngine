#if defined(_WIN32)

#include "Platform/WideText.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <climits>
#include <cstddef>

using GameEngine::Platform::Utf8ToWide;
using GameEngine::Platform::WideToUtf8;

namespace {

// A cast to int of this count gives 1, so a conversion that casts the size without a check
// converts one unit and returns it.
constexpr std::size_t kCountAboveIntRange = (std::size_t{1} << 32) + 1;

// A UTF-16 unit can encode as three UTF-8 bytes, so the UTF-8 form of this many units can pass
// the int count of Win32.
constexpr std::size_t kUnitsAboveThirdOfIntRange = static_cast<std::size_t>(INT_MAX) / 3 + 1;

// One page on every Windows target.
constexpr std::size_t kFirstPageBytes = 4096;

// Address space with no access, of which only the first page is committed and zero-filled. The
// range costs no commit charge. A read past the first page faults, and the test fails.
class ReservedMemory
{
  public:
    explicit ReservedMemory(std::size_t bytes)
        : m_Data(::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS))
    {
        if (m_Data != nullptr && ::VirtualAlloc(m_Data, kFirstPageBytes, MEM_COMMIT, PAGE_READWRITE) == nullptr)
        {
            ::VirtualFree(m_Data, 0, MEM_RELEASE);
            m_Data = nullptr;
        }
    }
    ~ReservedMemory()
    {
        if (m_Data != nullptr)
            ::VirtualFree(m_Data, 0, MEM_RELEASE);
    }
    ReservedMemory(const ReservedMemory&) = delete;
    ReservedMemory& operator=(const ReservedMemory&) = delete;

    void* Data() const { return m_Data; }

  private:
    void* m_Data;
};

} // namespace

// A two-byte sequence and a four-byte one: widening each byte instead of decoding it turns the
// first into two units and the second into four.
TEST(Utf8ToWide, DecodesMultiByteSequences)
{
    EXPECT_EQ(Utf8ToWide("caf\xC3\xA9.html"), std::wstring(L"café.html"));
    EXPECT_EQ(Utf8ToWide("\xF0\x9F\x8E\xAE"), std::wstring(L"\xD83C\xDFAE"));
    EXPECT_EQ(Utf8ToWide(""), std::wstring());
}

// Each invalid sequence decodes to U+FFFD and never to ASCII, so an overlong form of '-' cannot
// reach a command line as an option dash.
TEST(Utf8ToWide, ReplacesInvalidSequencesWithReplacementCharacter)
{
    EXPECT_EQ(Utf8ToWide("a\x80" "b"), std::wstring(L"a�b"));
    EXPECT_EQ(Utf8ToWide("a\xE2\x82"), std::wstring(L"a�"));
    EXPECT_EQ(Utf8ToWide("\xC0\xAD" "x"), std::wstring(L"��x"));
}

TEST(Utf8ToWide, KeepsEmbeddedNul)
{
    EXPECT_EQ(Utf8ToWide(std::string_view("a\0\xC3\xA9", 4)), std::wstring(L"a\0é", 3));
}

TEST(Utf8ToWide, RefusesTextLongerThanIntRange)
{
    ReservedMemory memory(kCountAboveIntRange);
    ASSERT_NE(memory.Data(), nullptr);
    EXPECT_EQ(Utf8ToWide(std::string_view(static_cast<const char*>(memory.Data()), kCountAboveIntRange)),
              std::wstring());
}

TEST(WideToUtf8, EncodesSurrogatePairsAndMultiByteCharacters)
{
    EXPECT_EQ(WideToUtf8(L"café.html"), std::string("caf\xC3\xA9.html"));
    EXPECT_EQ(WideToUtf8(L"\x05D0\x4E2D"), std::string("\xD7\x90\xE4\xB8\xAD"));
    EXPECT_EQ(WideToUtf8(L"\xD83C\xDFAE"), std::string("\xF0\x9F\x8E\xAE"));
    EXPECT_EQ(WideToUtf8(L""), std::string());
}

// A lone high half, a lone low half, and a high half at the end each encode as U+FFFD
// (EF BF BD); the units around them do not change.
TEST(WideToUtf8, ReplacesUnpairedSurrogatesWithReplacementCharacter)
{
    EXPECT_EQ(WideToUtf8(L"a\xD800" L"b"), std::string("a\xEF\xBF\xBD" "b"));
    EXPECT_EQ(WideToUtf8(L"a\xDC00" L"b"), std::string("a\xEF\xBF\xBD" "b"));
    EXPECT_EQ(WideToUtf8(L"a\xD83C"), std::string("a\xEF\xBF\xBD"));
}

TEST(WideToUtf8, KeepsEmbeddedNul)
{
    EXPECT_EQ(WideToUtf8(std::wstring_view(L"a\0é", 3)), std::string("a\0\xC3\xA9", 4));
}

TEST(WideToUtf8, RefusesTextWhoseUtf8CanPassIntRange)
{
    ReservedMemory memory(kUnitsAboveThirdOfIntRange * sizeof(wchar_t));
    ASSERT_NE(memory.Data(), nullptr);
    EXPECT_EQ(WideToUtf8(std::wstring_view(static_cast<const wchar_t*>(memory.Data()), kUnitsAboveThirdOfIntRange)),
              std::string());
}

#endif // _WIN32
