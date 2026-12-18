// app/main.cpp
//
// qtpyte-term: a small, complete terminal around the widget -- the user's
// shell, copy and paste, zoom, font choice, several windows. Everything here
// is host-application work done through TerminalWidget's public API; the
// widget itself is unchanged, so consumers of the library see no difference.
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCommandLineParser>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFontDialog>
#include <QGuiApplication>
#include <QKeySequence>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QSettings>
#include <QStandardPaths>

#include "qtpyte/ptysession.h"
#include "qtpyte/terminalwidget.h"

#ifndef QTPYTE_APP_VERSION
#define QTPYTE_APP_VERSION ""
#endif

namespace {

struct Shell {
    QString program;
    QStringList args;
};

struct Options {
    Shell shell;
    int scrollback = 5000;
};

// The user's shell, chosen the way the platform's own terminal chooses it.
// Same order as Omega's localshell.cpp.
//
// macOS: $SHELL, as a LOGIN shell (-l), which is what Terminal.app runs. A
// non-login shell skips ~/.zprofile / ~/.bash_profile, which is where
// Homebrew's PATH and most users' PATH edits live -- and an app started from
// Finder or a dmg inherits launchd's bare /usr/bin:/bin:/usr/sbin:/sbin, so
// without -l nothing the user installed is on PATH. /bin/zsh, the macOS
// default since 10.15, if $SHELL is unset.
//
// Linux: $SHELL, not a login shell; desktop terminals there start an
// interactive non-login shell and the session already carries the profile.
//
// Windows: PowerShell 7, then Windows PowerShell, then %ComSpec%.
Shell defaultShell() {
#if defined(Q_OS_WIN)
    for (const QString &name : {QStringLiteral("pwsh"), QStringLiteral("powershell")}) {
        const QString path = QStandardPaths::findExecutable(name);
        if (!path.isEmpty()) return {path, {QStringLiteral("-NoLogo")}};
    }
    const QString comspec = qEnvironmentVariable("ComSpec");
    return {comspec.isEmpty() ? QStringLiteral("cmd.exe") : comspec, {}};
#else
    const QString env = qEnvironmentVariable("SHELL");
    const bool usable = !env.isEmpty() && QFileInfo(env).isExecutable();
#if defined(Q_OS_MACOS)
    return {usable ? env : QStringLiteral("/bin/zsh"), {QStringLiteral("-l")}};
#else
    if (usable) return {env, {}};
    if (QFileInfo(QStringLiteral("/bin/bash")).isExecutable()) return {QStringLiteral("/bin/bash"), {}};
    return {QStringLiteral("/bin/sh"), {}};
#endif
#endif
}

// --- shortcuts ----------------------------------------------------------------
//
// On macOS Qt reports Cmd as ControlModifier, so "Ctrl+C" in a QKeySequence is
// Cmd+C there -- the Terminal.app bindings -- while the physical Control key
// still reaches the shell (its text is the control byte itself). Everywhere
// else plain Ctrl+letter belongs to the program in the terminal, so the
// application takes Ctrl+Shift, the same chords the widget and Omega use.
// Plain Ctrl+C must stay an interrupt; it is never bound here off macOS.
QKeySequence keys(const char *mac, const char *other) {
#if defined(Q_OS_MACOS)
    Q_UNUSED(other);
    return QKeySequence(QString::fromLatin1(mac));
#else
    Q_UNUSED(mac);
    return QKeySequence(QString::fromLatin1(other));
#endif
}

constexpr int kMinPoints = 6;
constexpr int kMaxPoints = 48;

QSettings settings() {
    return QSettings(QStringLiteral("anytermqt"), QStringLiteral("qtpyte-term"));
}

QFont defaultFont() {
    return QFontDatabase::systemFont(QFontDatabase::FixedFont);
}

QFont savedFont() {
    QFont font = defaultFont();
    const QString saved = settings().value(QStringLiteral("font")).toString();
    if (!saved.isEmpty()) font.fromString(saved);
    return font;
}

void saveFont(const QFont &font) {
    settings().setValue(QStringLiteral("font"), font.toString());
}

// Saves the window's geometry as it closes, for the next first window.
class GeometryKeeper : public QObject {
public:
    explicit GeometryKeeper(QMainWindow *window) : QObject(window), window_(window) {}

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == window_ && event->type() == QEvent::Close) {
            settings().setValue(QStringLiteral("geometry"), window_->saveGeometry());
        }
        return QObject::eventFilter(watched, event);
    }

private:
    QMainWindow *window_;
};

int g_open_windows = 0;

QMainWindow *openWindow(const Options &opts);

void showAbout(QWidget *parent, const qtpyte::TerminalWidget *terminal) {
    const QString version = QString::fromLatin1(QTPYTE_APP_VERSION);
    QMessageBox::about(
        parent, QStringLiteral("About qtpyte-term"),
        QStringLiteral("<b>qtpyte-term</b> %1<br><br>"
                       "A terminal built on the anytermqt widget.<br>"
                       "Terminal core: %2<br>Qt %3<br><br>"
                       "<a href=\"https://github.com/scottpeterman/anytermqt\">"
                       "github.com/scottpeterman/anytermqt</a>")
            .arg(version.isEmpty() ? QStringLiteral("(development build)") : version,
                 terminal->backendName(), QString::fromLatin1(qVersion())));
}

QMainWindow *openWindow(const Options &opts) {
    auto *window = new QMainWindow;
    window->setAttribute(Qt::WA_DeleteOnClose);

    auto *terminal = new qtpyte::TerminalWidget(window);
    terminal->setScrollbackSize(opts.scrollback);
    terminal->setTerminalFont(savedFont());
    window->setCentralWidget(terminal);

    // --- actions ---------------------------------------------------------------

    auto *newWindow = new QAction(QStringLiteral("New Window"), window);
    newWindow->setShortcut(keys("Ctrl+N", "Ctrl+Shift+N"));
    QObject::connect(newWindow, &QAction::triggered, [opts] { openWindow(opts); });

    auto *closeWindow = new QAction(QStringLiteral("Close Window"), window);
    closeWindow->setShortcut(keys("Ctrl+W", "Ctrl+Shift+W"));
    QObject::connect(closeWindow, &QAction::triggered, window, &QWidget::close);

    auto *quit = new QAction(QStringLiteral("Quit"), window);
    quit->setShortcut(keys("Ctrl+Q", "Ctrl+Shift+Q"));
    quit->setMenuRole(QAction::QuitRole);
    QObject::connect(quit, &QAction::triggered, qApp, &QApplication::closeAllWindows);

    // Copy with no selection does nothing rather than falling through: on
    // Linux and Windows the chord would otherwise reach the keymap as Ctrl+C,
    // an interrupt sent by a gesture that meant "copy" (same rule as Omega).
    auto *copy = new QAction(QStringLiteral("Copy"), window);
    copy->setShortcut(keys("Ctrl+C", "Ctrl+Shift+C"));
    copy->setEnabled(false);
    QObject::connect(copy, &QAction::triggered, terminal, [terminal] {
        if (terminal->hasSelection()) terminal->copySelection();
    });
    QObject::connect(terminal, &qtpyte::TerminalWidget::selectionChanged, copy,
                     &QAction::setEnabled);

    auto *paste = new QAction(QStringLiteral("Paste"), window);
    paste->setShortcut(keys("Ctrl+V", "Ctrl+Shift+V"));
    QObject::connect(paste, &QAction::triggered, terminal, [terminal] {
        const QString text = QGuiApplication::clipboard()->text();
        if (!text.isEmpty()) terminal->paste(text);
    });

    auto *selectAll = new QAction(QStringLiteral("Select All"), window);
    selectAll->setShortcut(keys("Ctrl+A", "Ctrl+Shift+A"));
    QObject::connect(selectAll, &QAction::triggered, terminal,
                     &qtpyte::TerminalWidget::selectAll);

    auto setPoints = [terminal](int points) {
        points = qBound(kMinPoints, points, kMaxPoints);
        QFont font = terminal->terminalFont();
        if (font.pointSize() == points) return;
        font.setPointSize(points);
        terminal->setTerminalFont(font);
        saveFont(font);
    };

    auto *zoomIn = new QAction(QStringLiteral("Bigger"), window);
    zoomIn->setShortcuts({QKeySequence(QStringLiteral("Ctrl+=")),
                          QKeySequence(QStringLiteral("Ctrl++"))});
    QObject::connect(zoomIn, &QAction::triggered, terminal, [terminal, setPoints] {
        setPoints(terminal->terminalFont().pointSize() + 1);
    });

    auto *zoomOut = new QAction(QStringLiteral("Smaller"), window);
    zoomOut->setShortcut(QKeySequence(QStringLiteral("Ctrl+-")));
    QObject::connect(zoomOut, &QAction::triggered, terminal, [terminal, setPoints] {
        setPoints(terminal->terminalFont().pointSize() - 1);
    });

    auto *zoomReset = new QAction(QStringLiteral("Default Size"), window);
    zoomReset->setShortcut(QKeySequence(QStringLiteral("Ctrl+0")));
    QObject::connect(zoomReset, &QAction::triggered, terminal, [terminal] {
        QFont font = terminal->terminalFont();
        font.setPointSize(defaultFont().pointSize());
        terminal->setTerminalFont(font);
        saveFont(font);
    });

    auto *chooseFont = new QAction(QStringLiteral("Font..."), window);
    QObject::connect(chooseFont, &QAction::triggered, window, [window, terminal] {
        bool ok = false;
        const QFont font = QFontDialog::getFont(&ok, terminal->terminalFont(), window,
                                                QStringLiteral("Terminal Font"),
                                                QFontDialog::MonospacedFonts);
        if (!ok) return;
        terminal->setTerminalFont(font);
        saveFont(font);
    });

    auto *about = new QAction(QStringLiteral("About qtpyte-term"), window);
    about->setMenuRole(QAction::AboutRole);
    QObject::connect(about, &QAction::triggered, window,
                     [window, terminal] { showAbout(window, terminal); });

    auto *aboutQt = new QAction(QStringLiteral("About Qt"), window);
    aboutQt->setMenuRole(QAction::AboutQtRole);
    QObject::connect(aboutQt, &QAction::triggered, qApp, &QApplication::aboutQt);

    // --- menus -------------------------------------------------------------------

    QMenu *file = window->menuBar()->addMenu(QStringLiteral("&File"));
    file->addAction(newWindow);
    file->addAction(closeWindow);
    file->addSeparator();
    file->addAction(quit);

    QMenu *edit = window->menuBar()->addMenu(QStringLiteral("&Edit"));
    edit->addAction(copy);
    edit->addAction(paste);
    edit->addAction(selectAll);

    QMenu *view = window->menuBar()->addMenu(QStringLiteral("&View"));
    view->addAction(zoomIn);
    view->addAction(zoomOut);
    view->addAction(zoomReset);
    view->addSeparator();
    view->addAction(chooseFont);

    QMenu *help = window->menuBar()->addMenu(QStringLiteral("&Help"));
    help->addAction(about);
    help->addAction(aboutQt);

    // Right-click menu. When the program in the terminal has asked for the
    // mouse (htop, vim with mouse=a, mc) the right button is its, so the menu
    // only opens with Shift held -- the xterm convention for reaching the
    // terminal's own menu past a mouse-reporting application.
    terminal->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(terminal, &QWidget::customContextMenuRequested, terminal,
                     [=](const QPoint &pos) {
        if (terminal->mouseReporting() &&
            !(QGuiApplication::keyboardModifiers() & Qt::ShiftModifier)) {
            return;
        }
        paste->setEnabled(!QGuiApplication::clipboard()->text().isEmpty());
        QMenu menu(terminal);
        menu.addAction(copy);
        menu.addAction(paste);
        menu.addAction(selectAll);
        menu.addSeparator();
        menu.addAction(zoomIn);
        menu.addAction(zoomOut);
        menu.addAction(zoomReset);
        menu.addAction(chooseFont);
        menu.exec(terminal->mapToGlobal(pos));
        paste->setEnabled(true);
    });

    // --- geometry ----------------------------------------------------------------

    window->resize(900, 560);
    if (g_open_windows == 0) {
        window->restoreGeometry(settings().value(QStringLiteral("geometry")).toByteArray());
    } else if (QWidget *active = QApplication::activeWindow()) {
        window->move(active->pos() + QPoint(28, 28));
    }
    window->installEventFilter(new GeometryKeeper(window));
    ++g_open_windows;
    QObject::connect(window, &QObject::destroyed, [] { --g_open_windows; });

    window->setWindowTitle(QFileInfo(opts.shell.program).fileName());
    window->show();

    // --- the session -------------------------------------------------------------
    //
    // The widget knows nothing about processes; a session supplies the bytes.
    // Swapping this for an SSH channel or a socket is the whole point of the
    // split, and would touch these lines and nothing else.
    auto *session = qtpyte::PtySession::create(terminal);
    qtpyte::attach(terminal, session);
    QObject::connect(session, &qtpyte::PtySession::finished, window,
                     [window](int) { window->close(); });

    if (!session->start(opts.shell.program, opts.shell.args, {},
                        terminal->columns(), terminal->terminalRows())) {
        // A message box, not stderr: the packaged build has no console.
        QMessageBox::critical(window, QStringLiteral("qtpyte-term"),
                              QStringLiteral("Could not start %1:\n%2")
                                  .arg(opts.shell.program, session->error()));
        window->close();
        return nullptr;
    }
    terminal->setFocus();
    return window;
}

}  // namespace

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("qtpyte-term"));
    QCoreApplication::setOrganizationName(QStringLiteral("anytermqt"));
    QCoreApplication::setApplicationVersion(QString::fromLatin1(QTPYTE_APP_VERSION));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("A terminal built on the anytermqt widget."));
    parser.addHelpOption();
    QCommandLineOption shell({QStringLiteral("s"), QStringLiteral("shell")},
                             QStringLiteral("Program to run, with no arguments. "
                                            "Default: your login shell ($SHELL; "
                                            "PowerShell on Windows)."),
                             QStringLiteral("path"));
    QCommandLineOption login({QStringLiteral("l"), QStringLiteral("login")},
                             QStringLiteral("Pass -l to the program (start it as a "
                                            "login shell). The default on macOS."));
    QCommandLineOption scrollback({QStringLiteral("b"), QStringLiteral("scrollback")},
                                  QStringLiteral("Scrollback rows to retain."),
                                  QStringLiteral("rows"),
                                  QStringLiteral("5000"));
    parser.addOption(shell);
    parser.addOption(login);
    parser.addOption(scrollback);
    parser.process(app);

    // An explicit -s runs exactly that program with no arguments -- what the
    // CI smoke tests rely on -- unless --login asks for -l as well.
    Options opts;
    opts.shell = defaultShell();
    if (parser.isSet(shell)) opts.shell = {parser.value(shell), {}};
    if (parser.isSet(login) && !opts.shell.args.contains(QStringLiteral("-l"))) {
        opts.shell.args << QStringLiteral("-l");
    }
    opts.scrollback = parser.value(scrollback).toInt();

    // Started from Finder, the dock or a desktop launcher, the working
    // directory is /. Terminals open in the home directory; one launched from
    // another terminal keeps that terminal's directory.
    if (QDir::currentPath() == QDir::rootPath()) QDir::setCurrent(QDir::homePath());

    if (!openWindow(opts)) return 1;
    return app.exec();
}
