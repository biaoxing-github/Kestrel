#include <QApplication>
#include <QDir>
#include <QFont>
#include <QWidget>
#include "../tools/bench/FirstFrame.h"

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    if (app.arguments().size() != 2)
        return 1;
    QFont font("Microsoft YaHei UI");
    font.setPixelSize(13);
    app.setFont(font);
    QWidget window;
    window.resize(1280, 800);
    kestrel::bench::FirstFrame first(window, [&](double ms) {
        const bool ok = ms >= 0 && kestrel::bench::writeJson(app.arguments().at(1),
            {{"firstFrameMs", ms}, {"cwd", QDir::currentPath()}, {"dpi", window.logicalDpiX()},
             {"devicePixelRatio", window.devicePixelRatioF()}, {"kind", "empty-qt-widgets"}});
        app.exit(ok ? 0 : 1);
    });
    QTimer::singleShot(15000, &app, [] { QCoreApplication::exit(2); });
    window.show();
    return app.exec();
}
