#include "editor/Document.h"

#include <algorithm>

#include <QByteArrayView>
#include <QFileInfo>

#include "core/CoreBridge.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"
#include "editor/Languages.h"

namespace kestrel {
Document::Document(quint64 id, QString path, const Theme& theme, QWidget* parking, Documents* owner)
    : QObject(owner)
    , m_id(id)
    , m_path(std::move(path))
    , m_view(new EditorView(theme, parking))
{
    m_textTimer.setSingleShot(true);
    m_textTimer.setInterval(150);
    connect(&m_textTimer, &QTimer::timeout, this, [this] { emit textSyncReady(m_textVersion); });
    connect(m_view, &ScintillaEditBase::modified, this,
            [this](Scintilla::ModificationFlags flags, Scintilla::Position pos, Scintilla::Position len,
                   Scintilla::Position, const QByteArray& text) {
        if (m_loading || !(int(flags) & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT)))
            return;
        ++m_textVersion;
        if (m_textCore) {
            const bool insert = int(flags) & SC_MOD_INSERTTEXT;
            // 通知的 QByteArray 借用 Scintilla 内存，桥接返回前拥有插入字节。
            m_textCore->text_edit(m_id, m_textVersion, size_t(pos), insert ? 0 : size_t(len),
                                 {reinterpret_cast<const uint8_t*>(text.constData()), insert ? size_t(text.size()) : 0});
        }
        emit textChanged(m_textVersion);
        if (m_textCore)
            m_textTimer.start();
    });
    connect(m_view, &ScintillaEditBase::savePointChanged, this, &Document::modifiedChanged);
    connect(m_view, &ScintillaEditBase::updateUi, this, [this] {
        const auto pos = m_view->sci(SCI_GETCURRENTPOS);
        const auto line = m_view->sci(SCI_LINEFROMPOSITION, pos);
        const auto start = m_view->sci(SCI_POSITIONFROMLINE, line);
        const int column = int(m_view->sci(SCI_COUNTCHARACTERS, start, pos)) + 1;
        if (m_cursorLine != int(line) + 1 || m_cursorColumn != column) {
            m_cursorLine = int(line) + 1;
            m_cursorColumn = column;
            emit cursorMoved(m_cursorLine, column);
        }
    });
}

Document::~Document()
{
    delete m_view.data();
}
EditorView* Document::view() const
{
    return m_view;
}
QByteArray Document::snapshotUtf8()
{
    const auto length = m_view->sci(SCI_GETLENGTH);
    // GETTEXT 直接复制 gap 两侧，不为采样把 gap 搬到文末；末尾另留 NUL 空间。
    QByteArray text(qsizetype(length) + 1, Qt::Uninitialized);
    m_view->sci(SCI_GETTEXT, uptr_t(length) + 1, sptr_t(text.data()));
    text.resize(qsizetype(length));
    return text;
}
void Document::retainTextMirror(const Core& core)
{
    Q_ASSERT(!m_textCore || m_textCore == &core);
    if (m_textConsumers++ == 0) {
        m_textCore = &core;
        const auto text = snapshotUtf8();
        core.text_seed(m_id, m_textVersion,
                       {reinterpret_cast<const uint8_t*>(text.constData()), size_t(text.size())});
    }
}
void Document::releaseTextMirror()
{
    if (--m_textConsumers == 0) {
        m_textTimer.stop();
        m_textCore->text_forget(m_id);
        m_textCore = nullptr;
    }
}
bool Document::flushTextSync()
{
    if (!m_textTimer.isActive())
        return false;
    m_textTimer.stop();
    emit textSyncReady(m_textVersion);
    return true;
}
bool Document::isModified() const
{
    return m_recovery.has_value() || (m_view && m_view->sci(SCI_GETMODIFY));
}
bool Document::isReadOnly() const
{
    return m_view && m_view->sci(SCI_GETREADONLY);
}

QString Document::eol() const
{
    const int mode = int(m_view->sci(SCI_GETEOLMODE));
    return mode == SC_EOL_CRLF ? "CRLF" : mode == SC_EOL_CR ? "CR" : "LF";
}

QString Document::languageName() const
{
    const auto* language = m_view->m_lang;
    if (!language)
        return QStringLiteral("纯文本");
    const QString id = QString::fromUtf8(language->id);
    return id == "python" ? "Python" : id == "java" ? "Java" : id == "go" ? "Go" : id;
}

void Document::rememberDisk()
{
    m_externalChangePending = false;
    const QFileInfo info(m_path);
    m_savedMtime = info.lastModified();
    m_savedSize = info.size();
    m_deleted = !info.exists();
}

QString Document::load(bool forceReadOnly)
{
    try {
        if (QFileInfo(m_path).size() > 10 * 1024 * 1024) {
            const auto snapshot = read_disk_snapshot(m_path.toStdString());
            const auto path = QString::fromUtf8(snapshot->snapshot_path().data(), qsizetype(snapshot->snapshot_path().size()));
            const auto document = m_view->sci(SCI_CREATEDISKDOCUMENT, snapshot->snapshot_skip(), sptr_t(path.utf16()));
            if (!document)
                return QStringLiteral("打开失败：无法建立大文件磁盘文档：%1").arg(m_path);
            m_loading = true;
            m_textTimer.stop();
            m_view->sci(SCI_SETDOCPOINTER, 0, document);
            m_view->sci(SCI_RELEASEDOCUMENT, 0, document);
            m_view->sci(SCI_SETCODEPAGE, SC_CP_UTF8);
            m_view->sci(SCI_SETEOLMODE, snapshot->snapshot_eol());
            m_view->sci(SCI_SETREADONLY, snapshot->snapshot_lossy() || forceReadOnly);
            m_view->setLanguage(nullptr);
            m_encoding = QString::fromUtf8(snapshot->snapshot_encoding().data(), qsizetype(snapshot->snapshot_encoding().size()));
            m_bom = snapshot->snapshot_bom();
            m_recovery.reset();
            m_forceReadOnly = forceReadOnly;
            m_loaded = true;
            m_loading = false;
            ++m_textVersion;
            // 既有小文件镜像由状态通知释放；磁盘正文不再复制回 Rust 全文镜像。
            rememberDisk();
            emit textChanged(m_textVersion);
            emit modifiedChanged(false);
            emit stateChanged();
            if (snapshot->snapshot_lossy())
                emit static_cast<Documents*>(parent())->message(QStringLiteral("解码有损，已只读打开：%1").arg(m_path));
            return {};
        }
        const auto loaded = read_text_file(m_path.toStdString());
        if (loaded.binary)
            return QStringLiteral("二进制文件不按文本打开：%1").arg(m_path);
        // 直接借用本次 Rust 返回的 UTF-8，装入 Scintilla 前不再复制整份文件。
        const auto data = QByteArrayView(loaded.text.data(), qsizetype(loaded.text.size()));
        m_encoding = QString::fromUtf8(loaded.encoding.data(), qsizetype(loaded.encoding.size()));
        m_bom = loaded.bom;
        m_recovery.reset();
        m_forceReadOnly = forceReadOnly;
        const bool withoutStyles = forceReadOnly || QFileInfo(m_path).size() > 10 * 1024 * 1024;
        installText(data, loaded.lossy || forceReadOnly, false, withoutStyles);
        rememberDisk();
        emit stateChanged();
        if (loaded.lossy)
            emit static_cast<Documents*>(parent())->message(QStringLiteral("解码有损，已只读打开：%1").arg(m_path));
        return {};
    } catch (const rust::Error& e) {
        return QStringLiteral("打开失败：%1").arg(QString::fromUtf8(e.what()));
    }
}

void Document::installText(QByteArrayView data, bool readOnly, bool recovered, bool withoutStyles)
{
    int eol = SC_EOL_LF;
    for (qsizetype i = 0; i < data.size(); ++i) {
        if (data[i] == '\r') {
            eol = i + 1 < data.size() && data[i + 1] == '\n' ? SC_EOL_CRLF : SC_EOL_CR;
            break;
        }
        if (data[i] == '\n')
            break;
    }
    m_loading = true;
    m_textTimer.stop();
    // 大文件即使仍可编辑也不分配逐字节样式；缩小后重新装入时恢复默认文档。
    const bool currentWithoutStyles = (m_view->sci(SCI_GETDOCUMENTOPTIONS) & SC_DOCUMENTOPTION_STYLES_NONE) != 0;
    if (withoutStyles != currentWithoutStyles || m_view->sci(SCI_ISDISKDOCUMENT)) {
        const auto document = m_view->sci(SCI_CREATEDOCUMENT, 0,
                                          withoutStyles ? SC_DOCUMENTOPTION_STYLES_NONE : SC_DOCUMENTOPTION_DEFAULT);
        m_view->sci(SCI_SETDOCPOINTER, 0, document);
        m_view->sci(SCI_RELEASEDOCUMENT, 0, document);
        m_view->sci(SCI_SETCODEPAGE, SC_CP_UTF8);
    }
    m_view->sci(SCI_SETREADONLY, 0);
    // Scintilla 的加载入口：磁盘快照不进入撤销历史，预留全文容量再一次装入。
    m_view->sci(SCI_SETUNDOCOLLECTION, 0);
    m_view->sci(SCI_CLEARALL);
    m_view->sci(SCI_ALLOCATE, uptr_t(data.size()));
    m_view->sci(SCI_ADDTEXT, uptr_t(data.size()), sptr_t(data.constData()));
    m_view->sci(SCI_SETEOLMODE, eol);
    m_view->sci(SCI_EMPTYUNDOBUFFER);
    m_view->sci(SCI_SETUNDOCOLLECTION, 1);
    m_view->sci(SCI_SETSAVEPOINT);
    if (recovered)
        m_view->sci(SCI_SETUNDOSAVEPOINT, uptr_t(-1));
    m_view->sci(SCI_SETREADONLY, readOnly);
    m_view->setLanguage(withoutStyles ? nullptr : languageForPath(m_path));
    m_loaded = true;
    m_loading = false;
    ++m_textVersion;
    if (m_textCore)
        m_textCore->text_seed(m_id, m_textVersion,
                             {reinterpret_cast<const uint8_t*>(data.constData()), size_t(data.size())});
    emit textChanged(m_textVersion);
    if (m_textCore)
        m_textTimer.start();
    emit modifiedChanged(recovered);
}

void Document::restore(const BackupSnapshot& snapshot)
{
    const auto& meta = snapshot.meta;
    m_encoding = meta.encoding;
    m_bom = meta.bom;
    m_savedMtime = meta.disk.mtimeMs ? QDateTime::fromMSecsSinceEpoch(*meta.disk.mtimeMs, Qt::UTC) : QDateTime();
    m_savedSize = meta.disk.size;
    m_deleted = !QFileInfo::exists(m_path);
    m_recovery.reset();
    installText(snapshot.utf8, false, true, false);
    m_view->sci(SCI_SETEOLMODE, meta.eol == "CRLF" ? SC_EOL_CRLF : meta.eol == "CR" ? SC_EOL_CR : SC_EOL_LF);
    emit stateChanged();
}

QString Document::write(const QString& path)
{
    if (isReadOnly())
        return QStringLiteral("只读文档不能保存：%1").arg(m_path);
    try {
        const size_t length = size_t(m_view->sci(SCI_GETLENGTH));
        auto writer = text_writer_begin(path.toStdString(), m_encoding.toStdString(), m_bom);
        constexpr size_t chunkBytes = 256 * 1024;
        for (size_t start = 0; start < length;) {
            size_t end = std::min(start + chunkBytes, length);
            // 不把 UTF-8 多字节字符拆在两个独立编码块之间。
            while (end < length) {
                const auto byte = static_cast<uint8_t>(m_view->sci(SCI_GETCHARAT, uptr_t(end)));
                if ((byte & 0xc0) != 0x80)
                    break;
                ++end;
            }
            QByteArray chunk(qsizetype(end - start), Qt::Uninitialized);
            Sci_TextRangeFull range{{Sci_Position(start), Sci_Position(end)}, chunk.data()};
            m_view->sci(SCI_GETTEXTRANGEFULL, 0, sptr_t(&range));
            writer->text_writer_chunk({reinterpret_cast<const uint8_t*>(chunk.constData()), size_t(chunk.size())});
            start = end;
        }
        const auto warning = writer->text_writer_finish();
        m_path = path;
        rememberDisk();
        m_view->sci(SCI_SETSAVEPOINT);
        m_view->setLanguage(QFileInfo(path).size() > 10 * 1024 * 1024 ? nullptr : languageForPath(path));
        emit stateChanged();
        m_saveWarning = QString::fromUtf8(warning.data(), qsizetype(warning.size()));
        return {};
    } catch (const rust::Error& e) {
        return QStringLiteral("保存失败：%1").arg(QString::fromUtf8(e.what()));
    }
}
} // namespace kestrel
