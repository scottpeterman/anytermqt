// src/vtbackend_ghostty.cpp
//
// libghostty-vt behind the VtBackend interface.
//
// Most of this is translation: ghostty addresses cells through grid
// references in one of four coordinate spaces and reports styles as tagged
// colours plus flag bits, and the widget wants pyte::Cell by viewport
// position. Three places are more than translation, because the two cores
// disagree about a concept and the interface takes pyte's side:
//
// ABSOLUTE LINES. The widget anchors a selection to a line number that keeps
// meaning the same text until that text is discarded. Ghostty's SCREEN
// coordinates start at the oldest row still held, so when history trims,
// every row's number drops. This backend keeps a running count of rows
// discarded (dropped_) and reports SCREEN y + dropped_. The count comes from a
// tracked grid reference parked on the newest row after every write: ghostty
// moves it as pages are pruned, and how far its SCREEN y fell is how many
// rows went. Resize is measured the same way, since reflow moves rows too.
//
// MODES. pyte calls back as each mode changes. Ghostty has no such callback,
// so after every write the modes the widget acts on are read and compared
// with what was last reported, and changes are reported in the same shape.
// The widget sees the state at the end of each feed rather than each
// transition inside it -- which is all it ever acted on.
//
// SCROLLBACK LIMIT. Ghostty trims history in whole pages (~400KB), so its
// line limit is approximate in both directions: measured against vt-1.0.2,
// what it holds moves between about one page of rows BELOW the limit and the
// limit itself -- up to ~570 rows short at 80 columns, ~230 at 200 (a page is
// a fixed number of cells, so narrower terminals fit more rows in one). It
// also has a byte limit that defaults to one page and wins if reached first.
//
// The widget's contract is pyte's: exactly N lines once N have been written.
// So the byte limit is switched off, ghostty is asked for N plus about two
// pages of headroom (marginRows(), recomputed when the width changes), and
// everything it holds beyond N is hidden -- treated as already discarded for
// line numbering, scrolling, the scrollbar and text out. The cost is a couple
// of pages of memory per terminal that nobody can see.
//
// PAINTING. cellAt() is called once per cell per frame. Answering each call
// with a grid-reference lookup costs four library calls a cell -- 12,000 a
// frame on a 200x60 screen, about 60% slower than pyte. Instead the viewport
// is snapshotted through ghostty's render-state API, which is built for
// exactly this, into a cell cache that is rebuilt only after something that
// can change what the viewport shows: a write, a resize, a scroll.
//
// OUTPUT WHILE SCROLLED BACK. pyte snaps the view to the live screen when
// anything is written; ghostty leaves it where it was. The widget's behaviour
// (and its tests) are built on the former, so feed() returns to the bottom
// after writing if the view was in history.

#include "qtpyte/vtbackend.h"

#include <ghostty/vt.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace qtpyte {
namespace {

// The DEC private modes the widget acts on (see TerminalWidget::handleMode).
struct WatchedMode {
    int number;
    bool last;
};

void appendUtf8(std::string &out, uint32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

void trimTrailingSpaces(std::string &text) {
    const std::size_t end = text.find_last_not_of(' ');
    if (end == std::string::npos) {
        text.clear();
    } else {
        text.erase(end + 1);
    }
}

int toPyteColor(const GhosttyStyleColor &c) {
    switch (c.tag) {
        case GHOSTTY_STYLE_COLOR_PALETTE:
            return static_cast<int>(c.value.palette);
        case GHOSTTY_STYLE_COLOR_RGB:
            return pyte::pack_rgb(c.value.rgb.r, c.value.rgb.g, c.value.rgb.b);
        default:
            return pyte::kDefaultColor;
    }
}

GhosttyPoint makePoint(GhosttyPointTag tag, int x, int y) {
    GhosttyPoint p{};
    p.tag = tag;
    p.value.coordinate.x = static_cast<uint16_t>(x);
    p.value.coordinate.y = static_cast<uint32_t>(y);
    return p;
}

class GhosttyBackend final : public VtBackend {
public:
    GhosttyBackend(int cols, int rows, int maxScrollback)
        : cols_(cols), rows_(rows) {
        if (ghostty_terminal_new(nullptr, &term_, static_cast<uint16_t>(cols),
                                 static_cast<uint16_t>(rows)) != GHOSTTY_SUCCESS) {
            throw std::runtime_error("ghostty_terminal_new failed");
        }
        ghostty_terminal_set(term_, GHOSTTY_TERMINAL_OPT_USERDATA, this);
        ghostty_terminal_set(term_, GHOSTTY_TERMINAL_OPT_WRITE_PTY,
                             reinterpret_cast<const void *>(&GhosttyBackend::onWritePty));
        // Kitty graphics off. The library would store images (10 MB by
        // default) that this widget never draws, and answer a=q queries as
        // if it could -- so a program would send pictures into a terminal
        // that shows blank cells. Zero disables the protocol: the sequences
        // are consumed and nothing is stored or acknowledged, which is what
        // the pyte backend does and what makes icat and friends fall back.
        const uint64_t noImages = 0;
        ghostty_terminal_set(term_, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT,
                             &noImages);
        if (ghostty_render_state_new(nullptr, &render_) != GHOSTTY_SUCCESS ||
            ghostty_render_state_row_iterator_new(nullptr, &rowIter_) != GHOSTTY_SUCCESS ||
            ghostty_render_state_row_cells_new(nullptr, &rowCells_) != GHOSTTY_SUCCESS) {
            throw std::runtime_error("ghostty render state allocation failed");
        }
        anchorScreen_ = activeScreen();
        reanchor();
        setMaxScrollback(maxScrollback);
        for (WatchedMode &m : modes_) {
            m.last = modeValue(m.number);
        }
    }

    ~GhosttyBackend() override {
        ghostty_mouse_event_free(mouseEvent_);
        ghostty_mouse_encoder_free(mouseEncoder_);
        if (anchor_ != nullptr) {
            ghostty_tracked_grid_ref_free(anchor_);
        }
        ghostty_render_state_row_cells_free(rowCells_);
        ghostty_render_state_row_iterator_free(rowIter_);
        ghostty_render_state_free(render_);
        ghostty_terminal_free(term_);
    }

    GhosttyBackend(const GhosttyBackend &) = delete;
    GhosttyBackend &operator=(const GhosttyBackend &) = delete;

    const char *name() const override { return "ghostty"; }

    void setResponder(Responder responder) override { responder_ = std::move(responder); }
    void setModeHandler(ModeHandler handler) override { modeHandler_ = std::move(handler); }

    // --- bytes and geometry --------------------------------------------------

    void feed(const char *data, std::size_t len) override {
        const bool wasScrolledBack = viewingHistory();
        ghostty_terminal_vt_write(term_, reinterpret_cast<const uint8_t *>(data), len);
        viewValid_ = false;
        if (wasScrolledBack || viewingHistory()) {
            scrollHistoryToBottom();
        }
        syncLines();
        reportModeChanges();
    }

    void resize(int cols, int rows) override {
        viewValid_ = false;
        const bool widthChanged = cols != cols_;
        cols_ = cols;
        rows_ = rows;
        ghostty_terminal_resize(term_, static_cast<uint16_t>(cols),
                                static_cast<uint16_t>(rows),
                                static_cast<uint32_t>(cellW_),
                                static_cast<uint32_t>(cellH_));
        syncLines();
        if (widthChanged) {
            applyScrollbackLimit();  // the headroom depends on the width
        }
    }

    void setCellPixelSize(int width, int height) override {
        cellW_ = std::max(1, width);
        cellH_ = std::max(1, height);
        ghostty_terminal_resize(term_, static_cast<uint16_t>(cols_),
                                static_cast<uint16_t>(rows_),
                                static_cast<uint32_t>(cellW_),
                                static_cast<uint32_t>(cellH_));
    }

    int cols() const override { return cols_; }
    int rows() const override { return rows_; }

    // --- what to draw ----------------------------------------------------------

    pyte::Cell cellAt(int x, int y) const override {
        if (x < 0 || y < 0 || x >= cols_ || y >= rows_) {
            return pyte::Cell{};
        }
        if (!viewValid_) {
            rebuildView();
        }
        return view_[static_cast<std::size_t>(y) * static_cast<std::size_t>(cols_) +
                     static_cast<std::size_t>(x)];
    }

    int cursorX() const override { return get<uint16_t>(GHOSTTY_TERMINAL_DATA_CURSOR_X); }
    int cursorY() const override { return get<uint16_t>(GHOSTTY_TERMINAL_DATA_CURSOR_Y); }

    bool alternateScreen() const override {
        return activeScreen() == GHOSTTY_TERMINAL_SCREEN_ALTERNATE;
    }

    // --- scrollback ------------------------------------------------------------

    void setMaxScrollback(int lines) override {
        maxScrollback_ = std::max(0, lines);
        applyScrollbackLimit();
    }
    int maxScrollback() const override { return maxScrollback_; }

    // What the widget may see: never more than the limit it asked for.
    int historySize() const override { return heldHistory() - hiddenRows(); }

    int historyPosition() const override {
        const GhosttyTerminalScrollbar bar = scrollbar();
        const uint64_t live = bar.total > bar.len ? bar.total - bar.len : 0;
        return static_cast<int>(live > bar.offset ? live - bar.offset : 0);
    }

    bool viewingHistory() const override {
        return !get<bool>(GHOSTTY_TERMINAL_DATA_VIEWPORT_ACTIVE);
    }

    void scrollHistoryUp(int n) override {
        scrollDelta(-n);
        clampViewToVisible();
    }
    void scrollHistoryDown(int n) override { scrollDelta(n); }

    void scrollHistoryTo(int position) override {
        const int history = historySize();
        position = std::clamp(position, 0, history);
        if (position == 0) {
            scrollHistoryToBottom();
            return;
        }
        scrollToRow(heldHistory() - position);
    }

    void scrollHistoryToBottom() override {
        viewValid_ = false;
        GhosttyTerminalScrollViewport s{};
        s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
        ghostty_terminal_scroll_viewport(term_, s);
    }

    // --- absolute line addressing -----------------------------------------------

    int firstLine() const override { return dropped() + hiddenRows(); }
    int endLine() const override { return dropped() + totalRows(); }
    int viewTop() const override { return dropped() + static_cast<int>(scrollbar().offset); }

    std::string lineAt(int line) const override {
        const int y = line - dropped();
        if (y < hiddenRows() || y >= totalRows()) {
            return std::string();
        }
        return rowText(GHOSTTY_POINT_TAG_SCREEN, y, 0, cols_);
    }

    std::string textInRange(int startLine, int startCol, int endLine,
                            int endCol) const override {
        // The same rules as pyte::Screen::text_in_range, so a selection copies
        // the same text whichever core is underneath: clamp to what is held,
        // slice by grid column, no newline (and no trim) where a row
        // autowrapped onto the next.
        if (endLine < startLine || (endLine == startLine && endCol <= startCol)) {
            return std::string();
        }
        startLine = std::max(startLine, firstLine());
        endLine = std::min(endLine, this->endLine() - 1);
        if (startLine > endLine) {
            return std::string();
        }

        const int base = dropped();
        const auto wraps = [this, base](int line) { return rowWraps(line - base); };
        const auto slice = [this, base](int line, int from, int to, bool trim) {
            std::string out = rowText(GHOSTTY_POINT_TAG_SCREEN, line - base,
                                      std::max(0, from), std::min(to, cols_));
            if (trim) {
                trimTrailingSpaces(out);
            }
            return out;
        };

        if (startLine == endLine) {
            return slice(startLine, startCol, endCol, true);
        }
        std::string out = slice(startLine, startCol, cols_, !wraps(startLine));
        for (int line = startLine + 1; line <= endLine; ++line) {
            if (!wraps(line - 1)) {
                out.push_back('\n');
            }
            const bool last = line == endLine;
            out += slice(line, 0, last ? endCol : cols_, last || !wraps(line));
        }
        return out;
    }

    // --- text out ---------------------------------------------------------------

    std::string viewLineText(int y) const override {
        if (y < 0 || y >= rows_) {
            return std::string();
        }
        return rowText(GHOSTTY_POINT_TAG_VIEWPORT, y, 0, cols_);
    }

    // --- mouse and focus reporting --------------------------------------------
    //
    // All of it is the library's: it tracks DECSET 9/1000/1002/1003 and the
    // 1005/1006/1015/1016 formats as the application sets them, and its
    // encoder reads both from the terminal before every event. Nothing here
    // keeps a second copy of that state to drift out of step.

    bool mouseTracking() const override {
        bool on = false;
        ghostty_terminal_get(term_, GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING, &on);
        return on;
    }

    std::string encodeMouse(const MouseEvent &e, int viewWidth,
                            int viewHeight) override {
        if (!ensureMouse()) {
            return {};
        }
        ghostty_mouse_encoder_set_from_terminal(mouseEncoder_, term_);

        // The grid starts at the top-left of the view; whatever the view has
        // beyond the last whole cell is padding, so a click there lands on
        // the last row or column rather than one past it.
        GhosttyMouseEncoderSize size = GHOSTTY_INIT_SIZED(GhosttyMouseEncoderSize);
        const int gridW = cols_ * cellW_;
        const int gridH = rows_ * cellH_;
        size.screen_width = static_cast<uint32_t>(std::max(viewWidth, gridW));
        size.screen_height = static_cast<uint32_t>(std::max(viewHeight, gridH));
        size.cell_width = static_cast<uint32_t>(cellW_);
        size.cell_height = static_cast<uint32_t>(cellH_);
        size.padding_right = size.screen_width - static_cast<uint32_t>(gridW);
        size.padding_bottom = size.screen_height - static_cast<uint32_t>(gridH);
        ghostty_mouse_encoder_set(mouseEncoder_, GHOSTTY_MOUSE_ENCODER_OPT_SIZE, &size);

        const bool anyPressed = e.anyButtonPressed;
        ghostty_mouse_encoder_set(mouseEncoder_,
                                  GHOSTTY_MOUSE_ENCODER_OPT_ANY_BUTTON_PRESSED,
                                  &anyPressed);

        GhosttyMouseAction action = GHOSTTY_MOUSE_ACTION_PRESS;
        switch (e.action) {
            case MouseEvent::Action::Press: action = GHOSTTY_MOUSE_ACTION_PRESS; break;
            case MouseEvent::Action::Release: action = GHOSTTY_MOUSE_ACTION_RELEASE; break;
            case MouseEvent::Action::Motion: action = GHOSTTY_MOUSE_ACTION_MOTION; break;
        }
        ghostty_mouse_event_set_action(mouseEvent_, action);
        if (e.button >= 1 && e.button <= 11) {
            ghostty_mouse_event_set_button(mouseEvent_,
                                           static_cast<GhosttyMouseButton>(e.button));
        } else {
            ghostty_mouse_event_clear_button(mouseEvent_);
        }
        GhosttyMods mods = 0;
        if (e.shift) mods |= GHOSTTY_MODS_SHIFT;
        if (e.ctrl) mods |= GHOSTTY_MODS_CTRL;
        if (e.alt) mods |= GHOSTTY_MODS_ALT;
        if (e.meta) mods |= GHOSTTY_MODS_SUPER;
        ghostty_mouse_event_set_mods(mouseEvent_, mods);

        // Kept inside the grid: a drag that leaves the window still reports,
        // pinned to the edge cell, which is what xterm does.
        GhosttyMousePosition pos{};
        pos.x = std::clamp(e.x, 0.0f, static_cast<float>(std::max(0, gridW - 1)));
        pos.y = std::clamp(e.y, 0.0f, static_cast<float>(std::max(0, gridH - 1)));
        ghostty_mouse_event_set_position(mouseEvent_, pos);

        uint8_t buf[128];
        size_t written = 0;
        if (ghostty_mouse_encoder_encode(mouseEncoder_, mouseEvent_, buf, sizeof(buf),
                                         &written) != GHOSTTY_SUCCESS) {
            return {};
        }
        return std::string(reinterpret_cast<const char *>(buf), written);
    }

    bool focusReporting() const override { return modeValue(1004); }

    std::string encodeFocus(bool gained) override {
        uint8_t buf[8];
        size_t written = 0;
        if (ghostty_focus_encode(gained ? GHOSTTY_FOCUS_GAINED : GHOSTTY_FOCUS_LOST, buf,
                                 sizeof(buf), &written) != GHOSTTY_SUCCESS) {
            return {};
        }
        return std::string(reinterpret_cast<const char *>(buf), written);
    }

    std::vector<std::string> historyLines() const override {
        const int held = heldHistory();
        std::vector<std::string> out;
        out.reserve(static_cast<std::size_t>(historySize()));
        for (int i = hiddenRows(); i < held; ++i) {
            out.push_back(rowText(GHOSTTY_POINT_TAG_HISTORY, i, 0, cols_));
        }
        return out;
    }

private:
    static void onWritePty(GhosttyTerminal, void *userdata, const uint8_t *data,
                           size_t len) {
        auto *self = static_cast<GhosttyBackend *>(userdata);
        if (self->responder_) {
            self->responder_(std::string(reinterpret_cast<const char *>(data), len));
        }
    }

    template <typename T>
    T get(GhosttyTerminalData what) const {
        T value{};
        ghostty_terminal_get(term_, what, &value);
        return value;
    }

    GhosttyTerminalScreen activeScreen() const {
        return get<GhosttyTerminalScreen>(GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN);
    }

    GhosttyTerminalScrollbar scrollbar() const {
        return get<GhosttyTerminalScrollbar>(GHOSTTY_TERMINAL_DATA_SCROLLBAR);
    }

    // About two pages of rows at the current width. A page holds a fixed
    // number of cells; ~570 rows at 80 columns was measured, so 2 * 570 * 80
    // cells, with a floor for very wide terminals.
    int marginRows() const { return std::max(512, 92000 / std::max(1, cols_)); }

    void applyScrollbackLimit() {
        std::size_t unlimited = SIZE_MAX;
        ghostty_terminal_set(term_, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &unlimited);
        // Zero means no scrollback at all, and ghostty erases history for it;
        // anything else gets the headroom.
        std::size_t n = maxScrollback_ == 0
                            ? 0
                            : static_cast<std::size_t>(maxScrollback_ + marginRows());
        ghostty_terminal_set(term_, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &n);
        viewValid_ = false;
        syncLines();
        clampViewToVisible();
    }

    // History rows ghostty actually holds, which can exceed the limit.
    int heldHistory() const {
        return static_cast<int>(get<std::size_t>(GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS));
    }

    // The oldest rows ghostty still holds past the requested limit. They are
    // treated as already discarded everywhere above this class.
    int hiddenRows() const { return std::max(0, heldHistory() - maxScrollback_); }

    // Every row the active screen holds, history and live, hidden included --
    // this is ghostty's SCREEN coordinate range.
    int totalRows() const { return heldHistory() + rows_; }

    void scrollToRow(int row) {
        viewValid_ = false;
        GhosttyTerminalScrollViewport s{};
        s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW;
        s.value.row = static_cast<std::size_t>(std::max(0, row));
        ghostty_terminal_scroll_viewport(term_, s);
    }

    // Keep the top of the view out of the hidden rows.
    void clampViewToVisible() {
        const int hidden = hiddenRows();
        if (hidden > 0 && static_cast<int>(scrollbar().offset) < hidden) {
            scrollToRow(hidden);
        }
    }

    int dropped() const {
        return activeScreen() == GHOSTTY_TERMINAL_SCREEN_ALTERNATE ? droppedAlt_
                                                                     : droppedPrimary_;
    }

    void scrollDelta(int delta) {
        viewValid_ = false;
        GhosttyTerminalScrollViewport s{};
        s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
        s.value.delta = delta;
        ghostty_terminal_scroll_viewport(term_, s);
    }

    // The encoder and its reusable event, made on the first mouse event so a
    // terminal nothing ever clicks in allocates neither.
    bool ensureMouse() {
        if (mouseEncoder_ != nullptr) {
            return true;
        }
        if (ghostty_mouse_encoder_new(nullptr, &mouseEncoder_) != GHOSTTY_SUCCESS) {
            mouseEncoder_ = nullptr;
            return false;
        }
        if (ghostty_mouse_event_new(nullptr, &mouseEvent_) != GHOSTTY_SUCCESS) {
            ghostty_mouse_encoder_free(mouseEncoder_);
            mouseEncoder_ = nullptr;
            mouseEvent_ = nullptr;
            return false;
        }
        // Motion within one cell is not reported -- xterm's behaviour, and
        // what applications expect from button- and any-event tracking.
        const bool trackLastCell = true;
        ghostty_mouse_encoder_set(mouseEncoder_, GHOSTTY_MOUSE_ENCODER_OPT_TRACK_LAST_CELL,
                                  &trackLastCell);
        return true;
    }

    bool modeValue(int number) const {
        GhosttyTerminalModeConfig c{};
        c.mode = ghostty_mode_new(static_cast<uint16_t>(number), false);
        ghostty_terminal_get(term_, GHOSTTY_TERMINAL_DATA_MODE, &c);
        return c.value;
    }

    void reportModeChanges() {
        for (WatchedMode &m : modes_) {
            const bool now = modeValue(m.number);
            if (now != m.last) {
                m.last = now;
                if (modeHandler_) {
                    modeHandler_(m.number, now, true);
                }
            }
        }
    }

    // --- absolute line bookkeeping ----------------------------------------------

    // Park the anchor on the newest row of the active screen.
    void reanchor() {
        anchorY_ = totalRows() - 1;
        const GhosttyPoint p = makePoint(GHOSTTY_POINT_TAG_SCREEN, 0, anchorY_);
        if (anchor_ == nullptr) {
            ghostty_terminal_grid_ref_track(term_, p, &anchor_);
        } else {
            ghostty_tracked_grid_ref_set(anchor_, term_, p);
        }
    }

    void syncLines() {
        const GhosttyTerminalScreen screen = activeScreen();
        if (screen != anchorScreen_) {
            // Entering the alternate screen starts a fresh numbering, as pyte's
            // fresh alternate store does; the primary keeps its count while
            // it waits.
            if (screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE) {
                droppedAlt_ = 0;
            }
            anchorScreen_ = screen;
            reanchor();
            return;
        }

        int &count = screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE ? droppedAlt_
                                                                  : droppedPrimary_;
        if (anchor_ == nullptr) {
            reanchor();
            return;
        }
        GhosttyPointCoordinate now{};
        if (
            ghostty_tracked_grid_ref_point(anchor_, GHOSTTY_POINT_TAG_SCREEN, &now) ==
                GHOSTTY_SUCCESS) {
            const int fell = anchorY_ - static_cast<int>(now.y);
            if (fell > 0) {
                count += fell;
            }
        } else {
            // The anchor row itself was discarded: one write produced more
            // than the whole scrollback. At least anchorY_ + 1 rows went; the
            // exact number is gone with them, and so is any selection that
            // pointed into them.
            count += anchorY_ + 1;
        }
        reanchor();
    }

    // --- cells and text -----------------------------------------------------------

    static void applyStyle(const GhosttyStyle &style, pyte::Attrs &attrs) {
        attrs.fg = toPyteColor(style.fg_color);
        attrs.bg = toPyteColor(style.bg_color);
        attrs.bold = (style.flags & GHOSTTY_STYLE_FLAG_BOLD) != 0;
        attrs.italic = (style.flags & GHOSTTY_STYLE_FLAG_ITALIC) != 0;
        attrs.underline = GHOSTTY_STYLE_UNDERLINE(style) != 0;
        attrs.reverse = (style.flags & GHOSTTY_STYLE_FLAG_INVERSE) != 0;
        attrs.strikethrough = (style.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH) != 0;
    }

    // Character and width from a raw cell; style is applied separately.
    static pyte::Cell fromRaw(GhosttyCell cell) {
        pyte::Cell out;
        GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
        ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
        if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL) {
            out.wide_continuation = true;
        }
        uint32_t cp = 0;
        ghostty_cell_get(cell, GHOSTTY_CELL_DATA_CODEPOINT, &cp);
        out.ch = (cp == 0 || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) ? U' '
                                                                    : static_cast<char32_t>(cp);
        return out;
    }

    // Snapshot the viewport into view_, one pass over rows and cells.
    void rebuildView() const {
        view_.assign(static_cast<std::size_t>(cols_) * static_cast<std::size_t>(rows_),
                     pyte::Cell{});
        viewValid_ = true;
        if (ghostty_render_state_update(render_, term_) != GHOSTTY_SUCCESS ||
            ghostty_render_state_get(render_, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR,
                                     &rowIter_) != GHOSTTY_SUCCESS) {
            return;
        }
        int y = 0;
        while (y < rows_ && ghostty_render_state_row_iterator_next(rowIter_)) {
            if (ghostty_render_state_row_get(rowIter_, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS,
                                             &rowCells_) == GHOSTTY_SUCCESS) {
                pyte::Cell *row = &view_[static_cast<std::size_t>(y) *
                                         static_cast<std::size_t>(cols_)];
                int x = 0;
                while (x < cols_ && ghostty_render_state_row_cells_next(rowCells_)) {
                    GhosttyCell raw = 0;
                    ghostty_render_state_row_cells_get(
                        rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw);
                    row[x] = fromRaw(raw);
                    bool styled = false;
                    ghostty_render_state_row_cells_get(
                        rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING, &styled);
                    if (styled) {
                        GhosttyStyle style{};
                        if (ghostty_render_state_row_cells_get(
                                rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE,
                                &style) == GHOSTTY_SUCCESS) {
                            applyStyle(style, row[x].attrs);
                        }
                    }
                    ++x;
                }
            }
            ++y;
        }
    }

    // Columns [from, to) of one row as UTF-8, untrimmed. A wide glyph's spacer
    // contributes nothing; its left half carries the character. Combining
    // marks come along with their base character.
    std::string rowText(GhosttyPointTag tag, int y, int from, int to) const {
        std::string out;
        for (int x = from; x < to; ++x) {
            GhosttyGridRef ref{};
            if (ghostty_terminal_grid_ref(term_, makePoint(tag, x, y), &ref) !=
                GHOSTTY_SUCCESS) {
                break;
            }
            GhosttyCell cell = 0;
            ghostty_grid_ref_cell(&ref, &cell);
            GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
            ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
            if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL) {
                continue;
            }
            uint32_t cps[8];
            size_t n = 0;
            ghostty_grid_ref_graphemes(&ref, cps, 8, &n);
            if (n == 0 || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) {
                out += ' ';
                continue;
            }
            for (size_t i = 0; i < n && i < 8; ++i) {
                appendUtf8(out, cps[i]);
            }
        }
        return out;
    }

    // Whether SCREEN row y soft-wrapped onto the next one.
    bool rowWraps(int y) const {
        GhosttyGridRef ref{};
        if (ghostty_terminal_grid_ref(term_, makePoint(GHOSTTY_POINT_TAG_SCREEN, 0, y),
                                      &ref) != GHOSTTY_SUCCESS) {
            return false;
        }
        GhosttyRow row = 0;
        if (ghostty_grid_ref_row(&ref, &row) != GHOSTTY_SUCCESS) {
            return false;
        }
        bool wrap = false;
        ghostty_row_get(row, GHOSTTY_ROW_DATA_WRAP, &wrap);
        return wrap;
    }

    GhosttyTerminal term_ = nullptr;
    int cols_;
    int rows_;
    int cellW_ = 8;
    int cellH_ = 16;
    int maxScrollback_ = 0;

    Responder responder_;
    ModeHandler modeHandler_;
    // 9/1000/1002/1003 are watched only so the widget hears when mouse
    // tracking turns on or off (pointer shape, motion events); the encoder
    // reads the modes from the terminal itself. 1004 likewise.
    WatchedMode modes_[8] = {{1, false},    {25, false},   {2004, false},
                             {9, false},    {1000, false}, {1002, false},
                             {1003, false}, {1004, false}};

    GhosttyMouseEncoder mouseEncoder_ = nullptr;
    GhosttyMouseEvent mouseEvent_ = nullptr;

    // Viewport snapshot for painting; see PAINTING above.
    GhosttyRenderState render_ = nullptr;
    mutable GhosttyRenderStateRowIterator rowIter_ = nullptr;
    mutable GhosttyRenderStateRowCells rowCells_ = nullptr;
    mutable std::vector<pyte::Cell> view_;
    mutable bool viewValid_ = false;

    GhosttyTrackedGridRef anchor_ = nullptr;
    GhosttyTerminalScreen anchorScreen_ = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
    int anchorY_ = 0;
    int droppedPrimary_ = 0;
    int droppedAlt_ = 0;
};

}  // namespace

std::unique_ptr<VtBackend> createVtBackend(int cols, int rows, int maxScrollback) {
    return std::make_unique<GhosttyBackend>(cols, rows, maxScrollback);
}

}  // namespace qtpyte
