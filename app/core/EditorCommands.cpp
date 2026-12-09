#include "core/EditorCommands.h"

#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QStandardPaths>

#include "core/AppContext.h"
#include "core/Commands.h"
#include "core/Workspace.h"
#include "editor/Document.h"
#include "editor/Documents.h"
#include "editor/EditorView.h"

namespace kestrel {
void registerEditorCommands(const AppContext& context, QWidget* window)
{
    auto& commands = context.commands;
    auto& docs = context.documents;
    auto& workspace = context.workspace;
    commands.add({"file.open", "打开文件", "文件", QKeySequence::Open, [&, window] {
                      const QString path = QFileDialog::getOpenFileName(window, "打开文件", workspace.root());
                      if (!path.isEmpty())
                          docs.open(path);
                  }});
    commands.add({"file.openFolder", "打开文件夹", "文件", {}, [&, window] {
                      const QString path = QFileDialog::getExistingDirectory(window, "打开文件夹", workspace.root());
                      workspace.switchTo(path, docs, window, Workspace::SwitchSource::Folder);
                  }});
    commands.add({"file.save", "保存", "文件", QKeySequence::Save, [&docs] {
                      if (auto* doc = docs.current())
                          docs.save(doc);
                  }});
    commands.add({"file.saveAs", "另存为", "文件", QKeySequence::SaveAs, [&docs, window] {
                      if (auto* doc = docs.current()) {
                          const QString path = QFileDialog::getSaveFileName(window, "另存为", doc->path());
                          if (!path.isEmpty())
                              docs.saveAs(doc, path);
                      }
                  }});
    // settings.open/Ctrl+,留给界面图形页，功能只保留独立JSON入口，避免同名注册。
    commands.add({"settings.openJson", "打开 settings.json", "设置", {}, [&docs] {
                      const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
                      QFile file(dir + "/settings.json");
                      if (!file.exists()) {
                          QDir().mkpath(dir);
                          if (!file.open(QIODevice::WriteOnly) || file.write("{\n    // 在这里覆盖默认设置\n}\n") < 0) {
                              emit docs.message("创建设置失败：" + file.errorString());
                              return;
                          }
                          file.close();
                      }
                      docs.open(file.fileName());
                  }});
    commands.add({"editor.toggleWordWrap", "切换自动换行", "编辑", QKeySequence(Qt::ALT | Qt::Key_Z), [&docs] {
                      if (auto* doc = docs.current()) {
                          auto* e = doc->view();
                          e->sci(SCI_SETWRAPMODE, e->sci(SCI_GETWRAPMODE) ? SC_WRAP_NONE : SC_WRAP_WORD);
                      }
                  }});
    commands.add({"editor.toggleComment", "切换行注释", "编辑", QKeySequence(Qt::CTRL | Qt::Key_Slash), [&docs] {
                      if (auto* doc = docs.current())
                          doc->view()->toggleComment();
                  }});
    commands.add(
        {"editor.addNextOccurrence", "选中下一个相同内容", "编辑", QKeySequence(Qt::CTRL | Qt::Key_D), [&docs] {
             if (auto* doc = docs.current()) {
                 // Scintilla 复用查找目标/标志；不能继承 FindBar 上一次正则的局部范围。
                 auto* view = doc->view();
                 view->sci(SCI_TARGETWHOLEDOCUMENT);
                 view->sci(SCI_SETSEARCHFLAGS, SCFIND_MATCHCASE);
                 view->sci(SCI_MULTIPLESELECTADDNEXT);
             }
         }});
    for (const bool crlf : {false, true}) {
        commands.add({crlf ? "editor.eolToCrlf" : "editor.eolToLf",
                      crlf ? "换行符转为 CRLF" : "换行符转为 LF",
                      "编辑",
                      {},
                      [&docs, crlf] {
                          if (auto* doc = docs.current(); doc && !doc->isReadOnly()) {
                              const int mode = crlf ? SC_EOL_CRLF : SC_EOL_LF;
                              doc->view()->sci(SCI_CONVERTEOLS, mode);
                              doc->view()->sci(SCI_SETEOLMODE, mode);
                              emit doc->stateChanged();
                          }
                      }});
    }
}
} // namespace kestrel
