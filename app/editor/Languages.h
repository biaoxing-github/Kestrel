#pragma once

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include <QString>

namespace kestrel {

// 主题中的语法角色；Lexilla 各词法器的样式号映射到这些角色，再由主题令牌（syn-*）上色。
enum class Role : uint8_t { Default, Keyword, Fn, Type, String, Number, Macro, Comment, Punct };

const char* roleToken(Role role);

// 一张静态表驱动扩展名识别、词法器、关键字、样式映射；新增语言只加一项数据（开发方案 4.3）。
struct Language {
    const char* id; // 同时作为 LSP languageId
    std::vector<const char*> exts;
    const char* lexer; // Lexilla 词法器名
    std::array<const char*, 4> keywords;
    const char* lineComment;
    std::vector<std::pair<int, Role>> styles;
    std::vector<std::pair<const char*, const char*>> props;
};

// 按扩展名查找；没有匹配时返回 nullptr（纯文本）。
const Language* languageForPath(const QString& path);

} // namespace kestrel
