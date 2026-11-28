// tests/test_backend.cpp
//
// The VtBackend contract, exercised through the widget. Every assertion here
// is about behaviour the widget and its hosts depend on, not about how a
// particular emulator gets there, so the same file runs whichever backend the
// build was configured with (QTPYTE_VT_BACKEND) and has to pass for each.
//
// The cases are the ones where two cores are most likely to disagree:
// absolute line numbers once history trims, a single write larger than the
// whole scrollback, modes the widget reads back, the view snapping to live
// on output, soft-wrapped rows in copied text, and double-width glyphs.

#include <QRegularExpression>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTest>

#include "qtpyte/terminalwidget.h"

using qtpyte::TerminalWidget;

namespace {

void setUp(TerminalWidget &term) {
    QFont font(QStringLiteral("Monospace"), 10);
    font.setStyleHint(QFont::Monospace);
    font.setFixedPitch(true);
    term.setTerminalFont(font);
    term.resize(800, 400);
    term.show();
    QCoreApplication::processEvents();
}

QByteArray numbered(const QString &prefix, int from, int to) {
    QByteArray bytes;
    for (int i = from; i <= to; ++i) {
        bytes += (prefix + QString::number(i) + QStringLiteral("\r\n")).toUtf8();
    }
    return bytes;
}

// Exact match on the trimmed line, so "x-1" does not find "x-10".
int lineEqualTo(const TerminalWidget &term, const QString &text) {
    for (int line = term.firstLine(); line < term.endLine(); ++line) {
        if (term.lineAt(line).trimmed() == text) {
            return line;
        }
    }
    return -1;
}

}  // namespace

class BackendTest : public QObject {
    Q_OBJECT

private slots:
    void names_its_backend();
    void held_lines_span_history_and_screen();
    void selection_survives_history_trimming();
    void trimmed_lines_read_back_empty();
    void one_write_larger_than_the_scrollback();
    void scrollback_holds_exactly_the_limit();
    void bracketed_paste_follows_the_stream();
    void the_last_mode_change_in_a_write_wins();
    void alternate_screen_round_trip_keeps_history();
    void output_while_scrolled_back_returns_to_live();
    void device_status_report_is_answered();
    void a_wrapped_row_copies_without_a_newline();
    void a_wide_glyph_takes_two_columns_and_copies_once();
    void kitty_graphics_queries_go_unanswered();
};

void BackendTest::names_its_backend() {
    TerminalWidget term;
    QVERIFY(!term.backendName().isEmpty());
    qInfo("backend: %s", qPrintable(term.backendName()));
}

void BackendTest::held_lines_span_history_and_screen() {
    TerminalWidget term;
    setUp(term);
    term.feed(numbered(QStringLiteral("held-"), 1, 120));
    QCOMPARE(term.endLine() - term.firstLine(),
             term.scrollbackSize() + term.terminalRows());
    QCOMPARE(term.viewTopLine(), term.endLine() - term.terminalRows());
}

void BackendTest::selection_survives_history_trimming() {
    TerminalWidget term;
    setUp(term);
    term.setScrollbackSize(50);
    term.feed(numbered(QStringLiteral("trim-"), 1, 200));

    const int line = lineEqualTo(term, QStringLiteral("trim-190"));
    QVERIFY(line >= 0);
    const int firstBefore = term.firstLine();
    term.setSelection(line, 0, line, term.columns());
    QCOMPARE(term.selectedText(), QStringLiteral("trim-190"));

    // Forty more rows push forty off the top of a full scrollback. The rows
    // still held keep their numbers, so the selection still names the same
    // text -- this is the thing absolute lines exist to guarantee.
    term.feed(numbered(QStringLiteral("more-"), 1, 40));
    QCOMPARE(term.firstLine(), firstBefore + 40);
    QCOMPARE(term.selectedText(), QStringLiteral("trim-190"));
    QCOMPARE(term.lineAt(line).trimmed(), QStringLiteral("trim-190"));
}

void BackendTest::trimmed_lines_read_back_empty() {
    TerminalWidget term;
    setUp(term);
    term.setScrollbackSize(50);
    term.feed(numbered(QStringLiteral("gone-"), 1, 100));
    const int line = lineEqualTo(term, QStringLiteral("gone-80"));
    QVERIFY(line >= 0);

    term.feed(numbered(QStringLiteral("later-"), 1, 200));
    QVERIFY(term.firstLine() > line);
    QVERIFY(term.lineAt(line).isEmpty());
}

void BackendTest::one_write_larger_than_the_scrollback() {
    TerminalWidget term;
    setUp(term);
    term.setScrollbackSize(50);
    term.feed(numbered(QStringLiteral("pre-"), 1, 30));
    const int endBefore = term.endLine();

    // Ten times the scrollback in one call: every row held before the write
    // is gone by the end of it.
    term.feed(numbered(QStringLiteral("big-"), 1, 500));

    QCOMPARE(term.scrollbackSize(), 50);
    QVERIFY(term.endLine() >= endBefore + 450);
    QCOMPARE(term.endLine() - term.firstLine(), 50 + term.terminalRows());
    QVERIFY(lineEqualTo(term, QStringLiteral("big-500")) >= 0);
    QCOMPARE(lineEqualTo(term, QStringLiteral("pre-1")), -1);
}

void BackendTest::scrollback_holds_exactly_the_limit() {
    // Across widths and limits, steady output and bursts: once more than the
    // limit has been written, exactly the limit is held -- not a page more,
    // not a page less. Narrow terminals are where a core that trims in fixed-
    // size pages is furthest off, so they are the point of the width list.
    // Coloured lines, because styles change how much fits in a page.
    for (int widthPx : {160, 320, 800, 1600}) {
        for (int limit : {50, 1000, 5000}) {
            TerminalWidget term;
            setUp(term);
            term.resize(widthPx, 400);
            QCoreApplication::processEvents();
            term.setScrollbackSize(limit);

            const int total = limit * 4 + 3000;
            for (int written = 0; written < total;) {
                // Alternate small writes and large bursts.
                const int n = (written / 1000) % 2 ? 900 : 7;
                QByteArray bytes;
                for (int i = 0; i < n; ++i, ++written) {
                    bytes += "\x1b[3" + QByteArray::number(written % 8) + "mline-" +
                             QByteArray::number(written) + "\x1b[0m\r\n";
                }
                term.feed(bytes);
                if (written > limit + term.terminalRows()) {
                    if (term.scrollbackSize() != limit) {
                        QFAIL(qPrintable(QStringLiteral(
                            "cols %1, limit %2, after %3 lines: holds %4")
                            .arg(term.columns()).arg(limit).arg(written)
                            .arg(term.scrollbackSize())));
                    }
                }
            }
            QCOMPARE(term.endLine() - term.firstLine(), limit + term.terminalRows());
        }
    }
}

void BackendTest::bracketed_paste_follows_the_stream() {
    TerminalWidget term;
    QVERIFY(!term.bracketedPaste());
    term.feed(QByteArray("\x1b[?2004h"));
    QVERIFY(term.bracketedPaste());
    term.feed(QByteArray("\x1b[?2004l"));
    QVERIFY(!term.bracketedPaste());
}

void BackendTest::the_last_mode_change_in_a_write_wins() {
    TerminalWidget term;
    term.feed(QByteArray("\x1b[?2004h prompt \x1b[?2004l output \x1b[?2004h"));
    QVERIFY(term.bracketedPaste());
}

void BackendTest::alternate_screen_round_trip_keeps_history() {
    TerminalWidget term;
    setUp(term);
    term.feed(numbered(QStringLiteral("shell-"), 1, 100));
    const int history = term.scrollbackSize();
    QVERIFY(history > 0);

    term.feed(QByteArray("\x1b[?1049h\x1b[H\x1b[2Jeditor text"));
    QVERIFY(term.alternateScreen());
    QVERIFY(term.screenText().startsWith(QStringLiteral("editor text")));

    term.feed(QByteArray("\x1b[?1049l"));
    QVERIFY(!term.alternateScreen());
    QCOMPARE(term.scrollbackSize(), history);
    QVERIFY(lineEqualTo(term, QStringLiteral("shell-1")) >= 0);
    QVERIFY(!term.screenText().contains(QStringLiteral("editor text")));
}

void BackendTest::output_while_scrolled_back_returns_to_live() {
    TerminalWidget term;
    setUp(term);
    term.feed(numbered(QStringLiteral("line-"), 1, 200));
    QScrollBar *bar = term.verticalScrollBar();
    bar->setValue(0);
    QCoreApplication::processEvents();
    QVERIFY(term.viewTopLine() < term.endLine() - term.terminalRows());

    term.feed(QByteArray("new output\r\n"));
    QCOMPARE(term.viewTopLine(), term.endLine() - term.terminalRows());
    QCOMPARE(bar->value(), bar->maximum());
}

void BackendTest::device_status_report_is_answered() {
    TerminalWidget term;
    QSignalSpy spy(&term, &TerminalWidget::dataReady);
    term.feed(QByteArray("\x1b[5;10H\x1b[6n"));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toByteArray(), QByteArray("\x1b[5;10R"));
}

void BackendTest::a_wrapped_row_copies_without_a_newline() {
    TerminalWidget term;
    setUp(term);
    const int cols = term.columns();
    // A word that straddles the right margin, so the seam falls mid-word and a
    // newline or a trim there would both show.
    QString text = QString(cols - 3, QLatin1Char('a')) + QStringLiteral("SEAMword");
    term.feed((text + QStringLiteral("\r\n")).toUtf8());

    const int first = lineEqualTo(term, QString(cols - 3, QLatin1Char('a')) +
                                            QStringLiteral("SEA"));
    QVERIFY(first >= 0);
    term.setSelection(first, 0, first + 1, cols);
    QCOMPARE(term.selectedText(), text);
}

void BackendTest::a_wide_glyph_takes_two_columns_and_copies_once() {
    TerminalWidget term;
    setUp(term);
    term.feed(QByteArray("ab\xe4\xb8\xad" "cd\r\n"));  // ab中cd
    const int line = lineEqualTo(term, QStringLiteral("ab中cd"));
    QVERIFY(line >= 0);
    // Columns: a=0 b=1 中=2,3 c=4 d=5. Columns 2..5 exclusive is the glyph and c.
    term.setSelection(line, 2, line, 5);
    QCOMPARE(term.selectedText(), QStringLiteral("中" "c"));
}

// Neither backend draws images, so neither may claim to. A kitty-capable
// terminal answers a=q with "OK"; a program that sees that sends pictures
// that would land as blank cells. Silence makes icat and friends fall back.
void BackendTest::kitty_graphics_queries_go_unanswered() {
    TerminalWidget term;
    QSignalSpy spy(&term, &TerminalWidget::dataReady);
    term.feed(QByteArray("\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\"));
    // A device status report after it, so the test proves the stream is
    // still being answered rather than passing on a stalled parser.
    term.feed(QByteArray("\x1b[6n"));
    QCOMPARE(spy.count(), 1);
    QVERIFY(spy.at(0).at(0).toByteArray().endsWith('R'));
}

QTEST_MAIN(BackendTest)
#include "test_backend.moc"
