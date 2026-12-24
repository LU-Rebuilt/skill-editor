// LU Skill Editor
// Graphical tool for viewing and editing behavior trees used by LEGO Universe skills.
//
// Data sources:
//   - CDClient SQLite (.sqlite) from DarkflameServer or community CDClient SQLite
//   - CDClient FDB (.fdb) from the original game client (via lu_assets parser)
//
// Usage:
//   skill_editor [cdclient.sqlite]
//
// If a path is given, loads it immediately. Otherwise use File > Open.

#include "main_window.h"
#include "appearance.h"

#include <QApplication>
#include <QFile>
#include <QMenuBar>
#include <QMessageBox>
#include <QSettings>

#include <exception>

// Undo and redo run straight from Qt's menu actions, so a failed write has no other place
// to be caught.
class Application : public QApplication {
public:
    using QApplication::QApplication;
    bool notify(QObject* receiver, QEvent* event) override {
        try {
            return QApplication::notify(receiver, event);
        } catch (const std::exception& e) {
            QMessageBox::warning(nullptr, "Error", e.what());
            return false;
        }
    }
};

int main(int argc, char* argv[]) {
    Application app(argc, argv);
    app.setOrganizationName("LU-Rebuilt");
    app.setApplicationName("SkillEditor");

    qt_common::applyAppearance();  // before the window is made
    skill_editor::MainWindow window;
    qt_common::addAppearanceMenu(window.menuBar());
    window.show();

    if (argc > 1) {
        window.load_database(argv[1]);
    } else {
        // Auto-load last used database
        QSettings settings;
        QString last = settings.value("last_cdclient").toString();
        if (!last.isEmpty() && QFile::exists(last)) {
            window.load_database(last.toStdString());
        }
    }

    return app.exec();
}
