#pragma once
#include <QString>

namespace kestrel {
// 外部工具列号在定位边界转换；javac 使用 UTF-16 单元及 8 列 Tab。
enum class TerminalColumnUnit { UnicodeCharacter, Utf8Byte, JavacVisualUtf16 };
// UTF-16 下标用于与 QString 及鼠标命中的文本映射；目标行列从 1 开始。
struct TerminalLink {
    QString path;
    int start = 0, length = 0, line = 1, column = 1;
    bool fileNameOnly = false;
    TerminalColumnUnit columnUnit = TerminalColumnUnit::UnicodeCharacter;
};
TerminalLink terminalLinkAt(const QString& text, int character, const QString& workspace);
} // namespace kestrel
