#include "core/Settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeySequence>
#include <QStandardPaths>
#include <QStringList>
#include <utility>

#include "core/CoreBridge.h"
#include "editor/Document.h"
#include "editor/Documents.h"

namespace kestrel {
namespace {
const QJsonObject& defaults()
{
    static const QJsonObject values{
        {"editor.fontFamily", "NSimSun"},
        {"editor.fontSize", 14},
        {"ui.scale", 110},
        {"editor.tabSize", 4},
        {"editor.insertSpaces", true},
        {"editor.wordWrap", false},
        {"editor.formatOnSave", false},
        {"terminal.shell", "pwsh.exe"},
        {"search.exclude", QJsonArray{"node_modules", "target", "dist", "build", ".venv"}},
        {"files.exclude", QJsonArray{}},
        {"files.largeFileMB", 50},
        {"lsp",
         QJsonObject{{"go", QJsonObject{{"command", QJsonArray{"gopls"}},
                                        {"roots", QJsonArray{"go.work", "go.mod"}},
                                        {"settings", QJsonObject{}}}},
                     {"python",
                      QJsonObject{{"command", QJsonArray{"basedpyright-langserver", "--stdio"}},
                                  {"roots", QJsonArray{"pyproject.toml", "setup.py", "setup.cfg", "requirements.txt"}},
                                  {"settings", QJsonObject{}}}},
                     {"java", QJsonObject{{"command", QJsonArray{"jdtls", "-data", "${dataDir}"}},
                                          {"roots", QJsonArray{"pom.xml", "build.gradle", "build.gradle.kts",
                                                               "settings.gradle"}},
                                          {"settings", QJsonObject{}}}},
                     {"c", QJsonObject{{"command", QJsonArray{"clangd"}},
                                       {"roots", QJsonArray{"CMakePresets.json", "CMakeUserPresets.json",
                                                            "compile_commands.json", ".clangd", "CMakeLists.txt"}},
                                       {"compileCommandsDir", ""},
                                       {"settings", QJsonObject{}}}},
                     {"cpp", QJsonObject{{"command", QJsonArray{"clangd"}},
                                         {"roots", QJsonArray{"CMakePresets.json", "CMakeUserPresets.json",
                                                              "compile_commands.json", ".clangd", "CMakeLists.txt"}},
                                         {"compileCommandsDir", ""},
                                         {"settings", QJsonObject{}}}},
                     {"idleShutdownMinutes", 10}}},
        {"keybindings", QJsonObject{}}};
    return values;
}

QString settingsPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/settings.json";
}

// 校验只在设置输入边界做一次；启动读取、JSON保存和图形写回共用。
QString validate(const QJsonObject& values)
{
    // 这些值直接用于 Scintilla；在用户输入边界拒绝无效类型和非正尺寸。
    for (auto it = defaults().begin(); it != defaults().end(); ++it) {
        if (!values.contains(it.key()))
            continue;
        const auto v = values.value(it.key());
        if (v.type() != it.value().type() || (v.isDouble() && (v.toDouble() <= 0 || v.toDouble() != v.toInt())))
            return QStringLiteral("设置 %1 的类型或数值无效").arg(it.key());
    }
    for (const char* key : {"search.exclude", "files.exclude"}) {
        for (const auto& item : values.value(key).toArray()) {
            if (!item.isString())
                return QStringLiteral("设置 %1 必须是 glob 字符串数组").arg(key);
        }
        // 在设置输入边界编译验证；下游缓存重建无需再处理同一份非法 glob。
        excludes_new("", QJsonDocument(values.value(key).toArray()).toJson(QJsonDocument::Compact).toStdString());
    }
    const auto lsp = values.value("lsp").toObject();
    if (lsp.contains("idleShutdownMinutes") &&
        (!lsp.value("idleShutdownMinutes").isDouble() || lsp.value("idleShutdownMinutes").toDouble() <= 0 ||
         lsp.value("idleShutdownMinutes").toDouble() > 1440))
        return QStringLiteral("lsp.idleShutdownMinutes 必须大于0且不超过1440");
    for (const auto& language : {QStringLiteral("go"), QStringLiteral("python"), QStringLiteral("java"),
                                 QStringLiteral("c"), QStringLiteral("cpp")}) {
        if (!lsp.contains(language))
            continue;
        if (!lsp.value(language).isObject())
            return QStringLiteral("lsp.%1 必须是对象").arg(language);
        const auto config = lsp.value(language).toObject();
        if ((language == "c" || language == "cpp") && config.contains("compileCommandsDir") &&
            !config.value("compileCommandsDir").isString())
            return QStringLiteral("lsp.%1.compileCommandsDir 必须是字符串").arg(language);
        for (const auto& name : {QStringLiteral("command"), QStringLiteral("roots")}) {
            if (!config.contains(name))
                continue;
            if (!config.value(name).isArray() || config.value(name).toArray().isEmpty())
                return QStringLiteral("lsp.%1.%2 必须是非空字符串数组").arg(language, name);
            for (const auto& part : config.value(name).toArray())
                if (!part.isString() || part.toString().isEmpty())
                    return QStringLiteral("lsp.%1.%2 含无效值").arg(language, name);
        }
        if (config.contains("settings") && !config.value("settings").isObject())
            return QStringLiteral("lsp.%1.settings 必须是对象").arg(language);
    }
    const auto keys = values.value("keybindings").toObject();
    for (auto it = keys.begin(); it != keys.end(); ++it) {
        if (!it.value().isString() ||
            (!it.value().toString().isEmpty() &&
             QKeySequence::fromString(it.value().toString(), QKeySequence::PortableText).isEmpty()))
            return QStringLiteral("快捷键 %1 无效").arg(it.key());
    }
    if (values.contains("ui.scale") &&
        (values.value("ui.scale").toInt() < 100 || values.value("ui.scale").toInt() > 150))
        return QStringLiteral("设置 ui.scale 必须是100–150之间的整数百分比");
    return {};
}

QString parseValues(const QByteArray& text, QJsonObject* values)
{
    if (!text.isValidUtf8())
        return QStringLiteral("settings.json 必须是UTF-8，请先转换编码");
    try {
        const auto json = jsonc_to_json(std::string(text.constData(), size_t(text.size())));
        const auto doc = QJsonDocument::fromJson(QByteArray(json.data(), qsizetype(json.size())));
        if (!doc.isObject())
            return QStringLiteral("settings.json 顶层必须是对象");
        *values = doc.object();
        return validate(*values);
    } catch (const rust::Error& e) {
        return QStringLiteral("解析设置失败：%1").arg(QString::fromUtf8(e.what()));
    }
}

QString readValues(QByteArray* text, QJsonObject* values)
{
    QFile file(settingsPath());
    if (!file.exists()) {
        *text = "{}";
    } else {
        if (!file.open(QIODevice::ReadOnly))
            return QStringLiteral("读取设置失败：%1").arg(file.errorString());
        *text = file.readAll();
        if (file.error() != QFile::NoError)
            return QStringLiteral("读取设置失败：%1").arg(file.errorString());
    }
    return parseValues(*text, values);
}
} // namespace

Settings::Settings(QObject* parent)
    : QObject(parent)
{
    const QString error = reload();
    if (!error.isEmpty())
        qWarning().noquote() << error;
}

QJsonValue Settings::value(const QString& key) const
{
    if (key == "lsp") {
        auto result = defaults().value(key).toObject();
        const auto supplied = m_values.value(key).toObject();
        for (auto it = supplied.begin(); it != supplied.end(); ++it) {
            if (it.value().isObject()) {
                auto language = result.value(it.key()).toObject();
                const auto fields = it.value().toObject();
                for (auto field = fields.begin(); field != fields.end(); ++field)
                    language.insert(field.key(), field.value());
                result.insert(it.key(), language);
            } else {
                result.insert(it.key(), it.value());
            }
        }
        return result;
    }
    return m_values.contains(key) ? m_values.value(key) : defaults().value(key);
}

QJsonValue Settings::defaultValue(const QString& key) const
{
    return defaults().value(key);
}

bool Settings::isOverridden(const QString& key) const
{
    return m_values.contains(key);
}

bool Settings::hasLspCommand(const QString& language) const
{
    return m_values.value("lsp").toObject().value(language).toObject().contains("command");
}

int Settings::startupUiScale(QString* error)
{
    // 本进程只捕获一次；图形页用它区分已保存的配置和实际生效倍率。
    static const auto startup = [] {
        QByteArray text;
        QJsonObject values;
        const QString error = readValues(&text, &values);
        const int scale = error.isEmpty() && values.contains("ui.scale") ? values.value("ui.scale").toInt()
                                                                         : defaults().value("ui.scale").toInt();
        return std::pair{scale, error};
    }();
    if (error)
        *error = startup.second;
    return startup.first;
}

QString Settings::writeError(const Documents& documents) const
{
    const auto error = documents.settingsWriteError(settingsPath());
    if (!error.isEmpty())
        return error;
    QByteArray text;
    QJsonObject values;
    return readValues(&text, &values);
}

bool Settings::setValue(const QString& key, const QJsonValue& value, Documents& documents)
{
    const auto fail = [&](const QString& error) {
        emit documents.message(error);
        return false;
    };
    const QString path = settingsPath();
    const QString dirty = documents.settingsWriteError(path);
    if (!dirty.isEmpty())
        return fail(dirty);
    if (key != "ui.scale" && key != "editor.fontFamily" && key != "editor.fontSize" && key != "editor.tabSize" &&
        key != "editor.insertSpaces" && key != "editor.wordWrap" && key != "editor.formatOnSave" &&
        key != "terminal.shell" && key != "files.largeFileMB")
        return fail(QStringLiteral("设置 %1 请在 settings.json 中编辑").arg(key));
    QByteArray text;
    QJsonObject values;
    const QString error = readValues(&text, &values);
    if (!error.isEmpty()) {
        // 最新磁盘输入损坏也须让打开中的设置页进入只读；待填值错误不走这里。
        if (m_lastError != error) {
            m_lastError = error;
            emit changed();
        }
        return fail(error);
    }
    if (!value.isUndefined()) {
        values.insert(key, value);
        const auto invalid = validate(values);
        if (!invalid.isEmpty())
            return fail(invalid);
    }
    try {
        // QJsonDocument只序列化新标量，不重新序列化用户对象。
        QByteArray scalar;
        if (!value.isUndefined()) {
            scalar = QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
            scalar = scalar.mid(1, scalar.size() - 2);
        }
        const auto edited = jsonc_edit_top_level(std::string(text.constData(), size_t(text.size())), key.toStdString(),
                                                 scalar.toStdString());
        const QByteArray next(edited.data(), qsizetype(edited.size()));
        if (next == text)
            return true;
        QJsonObject candidate;
        const auto invalid = parseValues(next, &candidate);
        if (!invalid.isEmpty())
            return fail(invalid);
        if (!QDir().mkpath(QFileInfo(path).absolutePath()))
            return fail(QStringLiteral("创建设置目录失败：%1").arg(path));
        const auto warning =
            write_text_file(path.toStdString(),
                            {reinterpret_cast<const uint8_t*>(next.constData()), size_t(next.size())}, "UTF-8", false);
        // 正文已经含原有BOM；UTF-8编码器原样写入，不能再额外追加一次。
        QStringList errors;
        for (auto* doc : documents.all()) {
            if (doc->path().compare(path, Qt::CaseInsensitive) == 0 && doc->isLoaded()) {
                const auto error = documents.reloadError(doc);
                if (!error.isEmpty())
                    errors.append(QStringLiteral("标签重新加载失败：%1").arg(error));
            }
        }
        // 已落盘后，标签显示与内存设置各自完成重载；一个失败不能跳过另一个结果或清理警告。
        const auto reloadError = reload();
        if (!reloadError.isEmpty())
            errors.append(QStringLiteral("设置重新加载失败：%1").arg(reloadError));
        const bool succeeded = errors.isEmpty();
        if (!succeeded)
            errors.prepend(reloadError.isEmpty() ? QStringLiteral("设置已写入并生效") : QStringLiteral("设置已写入"));
        if (!warning.empty())
            errors.append(QString::fromUtf8(warning.data(), qsizetype(warning.size())));
        if (!errors.isEmpty())
            emit documents.message(errors.join('\n'));
        return succeeded;
    } catch (const rust::Error& e) {
        return fail(QStringLiteral("写回设置失败：%1").arg(QString::fromUtf8(e.what())));
    }
}

QString Settings::reload()
{
    QByteArray text;
    QJsonObject values;
    const QString error = readValues(&text, &values);
    if (!error.isEmpty()) {
        // 有效配置不动，错误状态仍沿既有信号通知；相同错误不反复触发消费者。
        if (m_lastError != error) {
            m_lastError = error;
            emit changed();
        }
        return error;
    }
    m_values = values;
    m_lastError.clear();
    emit changed();
    return {};
}
} // namespace kestrel
