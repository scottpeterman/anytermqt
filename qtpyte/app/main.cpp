// app/main.cpp
//
// Host window for the terminal widget.
#include <QApplication>
#include <QCommandLineParser>
#include <QFileInfo>
#include <QMainWindow>
#include <QStandardPaths>

#include "qtpyte/ptysession.h"
#include "qtpyte/terminalwidget.h"

namespace {

struct Shell {
    QString program;
    QStringList args;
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
    for (const QString name : {QStringLiteral("pwsh"), QStringLiteral("powershell")}) {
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

}  // namespace

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("qtpyte-term"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("A terminal widget over the pyte emulation core."));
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
    Shell run = defaultShell();
    if (parser.isSet(shell)) run = {parser.value(shell), {}};
    if (parser.isSet(login) && !run.args.contains(QStringLiteral("-l"))) {
        run.args << QStringLiteral("-l");
    }

    QMainWindow window;
    auto *terminal = new qtpyte::TerminalWidget(&window);
    terminal->setScrollbackSize(parser.value(scrollback).toInt());
    window.setCentralWidget(terminal);
    window.resize(900, 560);
    window.setWindowTitle(QStringLiteral("qtpyte"));
    window.show();

    // The widget knows nothing about processes; a session supplies the bytes.
    // Swapping this for an SSH channel or a socket is the whole point of the
    // split, and would touch these lines and nothing else.
    auto *session = qtpyte::PtySession::create(terminal);
    qtpyte::attach(terminal, session);

    QObject::connect(session, &qtpyte::PtySession::finished,
                     &window, [&window](int) { window.close(); });

    if (!session->start(run.program, run.args, {},
                        terminal->columns(), terminal->terminalRows())) {
        qCritical("failed to start %s: %s",
                  qUtf8Printable(run.program),
                  qUtf8Printable(session->error()));
        return 1;
    }
    terminal->setFocus();
    return app.exec();
}
