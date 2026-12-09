#include "editor/Languages.h"

#include <QFileInfo>

#include <SciLexer.h>

namespace kestrel {

namespace {

constexpr const char* kPythonKeywords =
    "False None True and as assert async await break class continue def del elif else except finally for "
    "from global if import in is lambda nonlocal not or pass raise return try while with yield match case";
constexpr const char* kJavaKeywords =
    "abstract assert boolean break byte case catch char class const continue default do double else enum "
    "extends final finally float for goto if implements import instanceof int interface long native new "
    "package private protected public record return sealed short static strictfp super switch synchronized "
    "this throw throws transient try var void volatile while yield true false null";
constexpr const char* kGoKeywords =
    "break case chan const continue default defer else fallthrough for func go goto if import interface map "
    "package range return select struct switch type var true false nil iota";
constexpr const char* kGoTypes = "any bool byte comparable complex64 complex128 error float32 float64 int int8 "
                                 "int16 int32 int64 rune string uint uint8 uint16 uint32 uint64 uintptr";
constexpr const char* kCKeywords = "auto break case char const continue default do double else enum extern float for goto if inline int long register restrict return short signed sizeof static struct switch typedef union unsigned void volatile while _Alignas _Alignof _Atomic _Bool _Complex _Generic _Imaginary _Noreturn _Static_assert _Thread_local";
constexpr const char* kCppKeywords = "alignas alignof and and_eq asm auto bitand bitor bool break case catch char char8_t char16_t char32_t class compl concept const consteval constexpr constinit const_cast continue co_await co_return co_yield decltype default delete do double dynamic_cast else enum explicit export extern false float for friend goto if inline int long mutable namespace new noexcept not not_eq nullptr operator or or_eq private protected public register reinterpret_cast requires return short signed sizeof static static_assert static_cast struct switch template this thread_local throw true try typedef typeid typename union unsigned using virtual void volatile wchar_t while xor xor_eq";

// LexCPP（Java、Go 共用）的样式映射
const std::vector<std::pair<int, Role>> kCppStyles = {
    {SCE_C_WORD, Role::Keyword},
    {SCE_C_WORD2, Role::Type},
    {SCE_C_GLOBALCLASS, Role::Type},
    {SCE_C_STRING, Role::String},
    {SCE_C_CHARACTER, Role::String},
    {SCE_C_STRINGRAW, Role::String},
    {SCE_C_VERBATIM, Role::String},
    {SCE_C_STRINGEOL, Role::String},
    {SCE_C_NUMBER, Role::Number},
    {SCE_C_COMMENT, Role::Comment},
    {SCE_C_COMMENTLINE, Role::Comment},
    {SCE_C_COMMENTDOC, Role::Comment},
    {SCE_C_COMMENTLINEDOC, Role::Comment},
    {SCE_C_COMMENTDOCKEYWORD, Role::Comment},
    {SCE_C_PREPROCESSOR, Role::Macro},
    {SCE_C_OPERATOR, Role::Punct},
};

const std::vector<Language>& table()
{
    static const std::vector<Language> languages = {
        {"python",
         {"py", "pyi", "pyw"},
         "python",
         {kPythonKeywords},
         "#",
         {
             {SCE_P_WORD, Role::Keyword},
             {SCE_P_DEFNAME, Role::Fn},
             {SCE_P_CLASSNAME, Role::Type},
             {SCE_P_STRING, Role::String},
             {SCE_P_CHARACTER, Role::String},
             {SCE_P_TRIPLE, Role::String},
             {SCE_P_TRIPLEDOUBLE, Role::String},
             {SCE_P_FSTRING, Role::String},
             {SCE_P_FCHARACTER, Role::String},
             {SCE_P_FTRIPLE, Role::String},
             {SCE_P_FTRIPLEDOUBLE, Role::String},
             {SCE_P_STRINGEOL, Role::String},
             {SCE_P_NUMBER, Role::Number},
             {SCE_P_COMMENTLINE, Role::Comment},
             {SCE_P_COMMENTBLOCK, Role::Comment},
             {SCE_P_DECORATOR, Role::Macro},
             {SCE_P_OPERATOR, Role::Punct},
         },
         {}},
        {"java", {"java"}, "cpp", {kJavaKeywords}, "//", kCppStyles, {}},
        {"go", {"go"}, "cpp", {kGoKeywords, kGoTypes}, "//", kCppStyles, {{"lexer.cpp.backquoted.strings", "1"}}},
        {"c", {"c"}, "cpp", {kCKeywords}, "//", kCppStyles, {}},
        {"cpp", {"cc", "cpp", "cxx", "h", "hh", "hpp", "hxx", "inl"}, "cpp", {kCppKeywords}, "//", kCppStyles, {}},
    };
    return languages;
}

} // namespace

const char* roleToken(Role role)
{
    switch (role) {
    case Role::Keyword: return "syn-keyword";
    case Role::Fn: return "syn-fn";
    case Role::Type: return "syn-type";
    case Role::String: return "syn-string";
    case Role::Number: return "syn-number";
    case Role::Macro: return "syn-macro";
    case Role::Comment: return "syn-comment";
    case Role::Punct: return "syn-punct";
    case Role::Default: break;
    }
    return "fg-primary";
}

const Language* languageForPath(const QString& path)
{
    const QByteArray ext = QFileInfo(path).suffix().toLower().toUtf8();
    for (const Language& lang : table()) {
        for (const char* e : lang.exts) {
            if (ext == e)
                return &lang;
        }
    }
    return nullptr;
}

} // namespace kestrel
