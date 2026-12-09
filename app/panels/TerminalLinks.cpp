#include "panels/TerminalLinks.h"
#include <QDir>
#include <QRegularExpression>
#include <QUrl>
#include <algorithm>

namespace kestrel {
namespace {
QList<TerminalLink> parseLinks(const QString& text, const QString& workspace)
{
    // 参考 VS Code terminalLinkParsing.ts 的路径/行列后缀规则组织，按本项目范围重新实现。
    // https://github.com/microsoft/vscode/blob/main/src/vs/workbench/contrib/terminalContrib/links/browser/terminalLinkParsing.ts
    // 带引号的路径先解析，避免盘符与空格被通用规则拆开。
    struct Pattern {
        QRegularExpression expression;
        bool fileNameOnly;
        bool javac = false;
    };
    static const Pattern patterns[] = {
        {QRegularExpression(R"re(((?:/?[A-Za-z]:[\\/])[^<>"'\r\n]*?\.java):\[([0-9]+),\s*([0-9]+)\])re"), false, true},
        {QRegularExpression(R"re(File "([^"]+)", line ([0-9]+))re"), false},
        {QRegularExpression(R"re(\(([\w.$-]+\.java):([0-9]+)\))re"), true},
        {QRegularExpression(R"re(["']([^"']+)["']:([0-9]+)(?::([0-9]+))?)re"), false},
        {QRegularExpression(R"re(["']([^"']+):([0-9]+)(?::([0-9]+))?["'])re"), false},
        {QRegularExpression(
             R"re(((?:[A-Za-z]:[\\/]|\.{0,2}[\\/])?[^\s"'<>():]+(?:[\\/][^\s"'<>():]+)*)\(([0-9]+)(?:,\s*([0-9]+))?\))re"),
         false},
        {QRegularExpression(
             R"re(((?:[A-Za-z]:[\\/]|\.{0,2}[\\/])?[^\s"'<>():]+(?:[\\/][^\s"'<>():]+)*):([0-9]+)(?::([0-9]+))?)re"),
         false}};
    QList<TerminalLink> links;
    // 先拆行列再交 QUrl 解码，URI 区域不再交通用规则，避免非法 URI 被降格为路径。
    QList<QPair<int, int>> uriSpans;
    static const QRegularExpression uriPattern(R"re(file://[^\s"'<>]+)re");
    static const QRegularExpression suffix(R"re((?::\[([0-9]+),\s*([0-9]+)\]|:([0-9]+)(?::([0-9]+))?)$)re");
    auto uris = uriPattern.globalMatch(text);
    while (uris.hasNext()) {
        const auto match = uris.next();
        uriSpans.append({match.capturedStart(), match.capturedEnd()});
        QString value = match.captured();
        if (value.endsWith(':'))
            value.chop(1);
        TerminalLink link;
        link.start = match.capturedStart();
        link.length = value.size();
        const auto location = suffix.match(value);
        if (location.hasMatch()) {
            const bool javac = !location.captured(1).isEmpty();
            bool valid = false;
            link.line = location.captured(javac ? 1 : 3).toInt(&valid);
            if (!valid || link.line < 1)
                continue;
            const QString column = location.captured(javac ? 2 : 4);
            if (!column.isEmpty()) {
                link.column = column.toInt(&valid);
                if (!valid || link.column < 1)
                    continue;
            }
            if (javac)
                link.columnUnit = TerminalColumnUnit::JavacVisualUtf16;
            value.truncate(location.capturedStart());
        }
        QUrl url(value, QUrl::StrictMode);
        if (!url.isValid() || !url.isLocalFile())
            continue;
        url.setQuery(QString());
        url.setFragment(QString());
        link.path = QDir::cleanPath(url.toLocalFile());
        if (link.path.isEmpty() || QDir::isRelativePath(link.path))
            continue;
        if (link.columnUnit != TerminalColumnUnit::JavacVisualUtf16 && link.path.endsWith(".go"))
            link.columnUnit = TerminalColumnUnit::Utf8Byte;
        links.append(std::move(link));
    }
    for (const auto& pattern : patterns) {
        auto matches = pattern.expression.globalMatch(text);
        while (matches.hasNext()) {
            const auto m = matches.next();
            if (std::any_of(uriSpans.cbegin(), uriSpans.cend(), [&](const auto& span) {
                    return m.capturedStart() < span.second && m.capturedEnd() > span.first;
                }))
                continue;
            TerminalLink link;
            link.path = m.captured(1);
            link.columnUnit = pattern.javac ? TerminalColumnUnit::JavacVisualUtf16
                                           : link.path.endsWith(".go") ? TerminalColumnUnit::Utf8Byte
                                                                       : TerminalColumnUnit::UnicodeCharacter;
            if (pattern.javac && link.path.size() > 3 && link.path[0] == '/' && link.path[1].isLetter() && link.path[2] == ':')
                link.path.remove(0, 1);
            link.start = m.capturedStart();
            link.length = m.capturedLength();
            bool valid = false;
            link.line = m.captured(2).toInt(&valid);
            if (!valid || link.line < 1)
                continue;
            if (!m.captured(3).isEmpty()) {
                link.column = m.captured(3).toInt(&valid);
                if (!valid || link.column < 1)
                    continue;
            }
            link.fileNameOnly = pattern.fileNameOnly;
            if (!link.fileNameOnly) {
                link.path = QDir::fromNativeSeparators(link.path);
                if (QDir::isRelativePath(link.path)) {
                    link.path = workspace.isEmpty() ? QString() : QDir(workspace).absoluteFilePath(link.path);
                }
                if (!link.path.isEmpty())
                    link.path = QDir::cleanPath(link.path);
            }
            links.append(std::move(link));
        }
    }
    return links;
}
} // namespace
TerminalLink terminalLinkAt(const QString& text, int character, const QString& workspace)
{
    // VS Code 按行提取链接后再命中范围；鼠标在同一输出行移动不重复执行整组正则。
    // 仅留一行派生结果，文本或工作区变化立即替换，不缓存终端网格或磁盘状态。
    struct LineCache {
        QString text, workspace;
        QList<TerminalLink> links;
    };
    static thread_local LineCache cache;
    if (cache.text != text || cache.workspace != workspace) {
        cache = {text, workspace, parseLinks(text, workspace)};
    }
    for (const auto& link : cache.links)
        if (character >= link.start && character < link.start + link.length)
            return link.path.isEmpty() ? TerminalLink{} : link;
    return {};
}
} // namespace kestrel
