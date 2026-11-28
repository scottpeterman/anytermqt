// include/qtpyte/vtbackend.h
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pyte/cell.h"

namespace qtpyte {

// The terminal emulator as the widget sees it: bytes in, a grid of cells out,
// plus the scrollback and line addressing that selection and the scrollbar
// are built on.
//
// This is the seam between TerminalWidget and whatever parses the escape
// sequences. The widget used to hold a pyte::Screen and a pyte::Stream
// directly and call into them from forty-odd places; every one of those calls
// is a method here now, and nothing above this header knows which emulator is
// underneath. One backend is compiled in, chosen by QTPYTE_VT_BACKEND at
// configure time -- see createVtBackend().
//
// The interface is deliberately the widget's vocabulary rather than any
// emulator's. Where pyte and another core disagree about a concept -- what an
// absolute line number means once history trims, or whether mode changes are
// pushed or polled -- the backend adapts to this contract, not the other way
// round. That is what lets the widget, its tests and every host above it stay
// unchanged when the backend is swapped.
//
// Cells are reported as pyte::Cell / pyte::Attrs. Those are plain value types
// with no behaviour, the palette already maps their colour encoding, and the
// pyte core is always linked because it is the default backend. A different
// backend converts into them.
//
// Not thread-safe, and not meant to be: the widget owns its backend and calls
// it only from the thread the widget lives on.
class VtBackend {
public:
    // Bytes the emulator owes the far end: replies to DSR, DA and similar.
    using Responder = std::function<void(const std::string &)>;
    // A mode was set or reset: (mode number, set, DEC private?). Called after
    // the change has taken effect. A backend whose core does not push mode
    // changes detects them and calls this itself, for the modes the widget
    // acts on at least: 1 (DECCKM), 25 (DECTCEM) and 2004 (bracketed paste).
    using ModeHandler = std::function<void(int, bool, bool)>;

    virtual ~VtBackend() = default;

    // Which emulator this is, for diagnostics and for tests that need to know.
    virtual const char *name() const = 0;

    virtual void setResponder(Responder responder) = 0;
    virtual void setModeHandler(ModeHandler handler) = 0;

    // --- bytes and geometry --------------------------------------------------

    virtual void feed(const char *data, std::size_t len) = 0;
    virtual void resize(int cols, int rows) = 0;
    // The pixel size of one cell, for cores that answer pixel-geometry
    // queries (XTWINOPS 14t/16t) themselves. Optional: pyte does not.
    virtual void setCellPixelSize(int width, int height) {
        (void)width;
        (void)height;
    }
    virtual int cols() const = 0;
    virtual int rows() const = 0;

    // --- what to draw ----------------------------------------------------------

    // The cell at (x, y) of the VIEWPORT: the live screen, or history when the
    // view is scrolled back. Returned by value so a backend that has no cell
    // array of its own can build one.
    virtual pyte::Cell cellAt(int x, int y) const = 0;

    // Live cursor position, 0-based. Meaningful for drawing only while
    // viewingHistory() is false.
    virtual int cursorX() const = 0;
    virtual int cursorY() const = 0;

    virtual bool alternateScreen() const = 0;

    // Called once a frame has been painted. A backend that tracks dirty rows
    // resets them here; one that does not can ignore it.
    virtual void clearDirty() {}

    // --- scrollback ------------------------------------------------------------

    virtual void setMaxScrollback(int lines) = 0;
    virtual int maxScrollback() const = 0;

    // Rows held above the live screen, and how far the view is scrolled back
    // into them (0 = live).
    virtual int historySize() const = 0;
    virtual int historyPosition() const = 0;
    virtual bool viewingHistory() const = 0;

    virtual void scrollHistoryUp(int n) = 0;
    virtual void scrollHistoryDown(int n) = 0;
    // Absolute: 0 is live, historySize() the oldest row. Out of range clamps.
    virtual void scrollHistoryTo(int position) = 0;
    virtual void scrollHistoryToBottom() = 0;

    // --- absolute line addressing -----------------------------------------------
    //
    // One numbering for every row held, history and live screen alike, in
    // which a line keeps its number until it is discarded. Selection is
    // anchored to these. firstLine() is the oldest row held, endLine() one
    // past the newest, viewTop() the line at the top of the viewport.

    virtual int firstLine() const = 0;
    virtual int endLine() const = 0;
    virtual int viewTop() const = 0;

    // Empty for a line that is not (or no longer) held.
    virtual std::string lineAt(int line) const = 0;

    // From (startLine, startCol) to (endLine, endCol), end column exclusive,
    // rows joined with '\n', trailing spaces trimmed per row. Columns are grid
    // columns: a double-width glyph spans two and contributes one character.
    virtual std::string textInRange(int startLine, int startCol, int endLine,
                                    int endCol) const = 0;

    // --- text out ---------------------------------------------------------------

    // One VIEWPORT row as text, full width, untrimmed.
    virtual std::string viewLineText(int y) const = 0;
    // Every history row, oldest first.
    virtual std::vector<std::string> historyLines() const = 0;

    // --- mouse and focus reporting -----------------------------------------------
    //
    // Optional, and defaulted so a core that does not track the mouse modes
    // needs no code: mouseTracking() stays false and the widget keeps the
    // mouse for selection. The ghostty core implements all four; pyte does
    // not parse DECSET 9/1000/1002/1003/1006 and leaves them at the defaults.

    struct MouseEvent {
        enum class Action { Press, Release, Motion };
        Action action = Action::Press;
        // 0 = no button (motion with nothing held), 1 left, 2 right,
        // 3 middle, 4/5 wheel up/down, 6/7 wheel left/right.
        int button = 0;
        // Pixels from the top-left of the cell grid.
        float x = 0.0f;
        float y = 0.0f;
        bool shift = false;
        bool ctrl = false;
        bool alt = false;
        bool meta = false;
        // Whether any button is held, for motion while dragging.
        bool anyButtonPressed = false;
    };

    // Whether the application has turned on any mouse tracking mode
    // (X10, normal, button-event or any-event).
    virtual bool mouseTracking() const { return false; }

    // The bytes to send the application for one mouse event, in whatever
    // tracking mode and format it asked for; empty when the event is not
    // reported (motion in a mode that only wants clicks, motion within the
    // same cell). viewWidth/viewHeight are the pixel size of the area events
    // are measured in; the grid starts at its top-left.
    virtual std::string encodeMouse(const MouseEvent &event, int viewWidth,
                                    int viewHeight) {
        (void)event;
        (void)viewWidth;
        (void)viewHeight;
        return {};
    }

    // Focus reporting (DECSET 1004): whether it is on, and the bytes for
    // focus gained or lost.
    virtual bool focusReporting() const { return false; }
    virtual std::string encodeFocus(bool gained) {
        (void)gained;
        return {};
    }
};

// The backend this build was configured with, sized cols x rows with the given
// scrollback budget.
std::unique_ptr<VtBackend> createVtBackend(int cols, int rows, int maxScrollback);

}  // namespace qtpyte
