// src/vtbackend_pyte.cpp
//
// The pyte core behind the VtBackend interface. Every method is a direct call
// into pyte::Screen or pyte::Stream -- the interface was cut from exactly what
// the widget used to call on them, so this layer adds no behaviour. If a test
// that passed before the interface existed fails with this backend, the bug is
// in the plumbing, not in pyte.

#include "qtpyte/vtbackend.h"

#include "pyte/screen.h"
#include "pyte/stream.h"

namespace qtpyte {
namespace {

class PyteBackend final : public VtBackend {
public:
    PyteBackend(int cols, int rows, int maxScrollback)
        : screen_(cols, rows, maxScrollback), stream_(screen_) {}

    const char *name() const override { return "pyte"; }

    void setResponder(Responder responder) override {
        stream_.set_responder(std::move(responder));
    }
    void setModeHandler(ModeHandler handler) override {
        stream_.set_mode_handler(std::move(handler));
    }

    void feed(const char *data, std::size_t len) override { stream_.feed(data, len); }
    void resize(int cols, int rows) override { screen_.resize(cols, rows); }
    int cols() const override { return screen_.cols(); }
    int rows() const override { return screen_.rows(); }

    pyte::Cell cellAt(int x, int y) const override { return screen_.at(x, y); }
    int cursorX() const override { return screen_.cursor_x(); }
    int cursorY() const override { return screen_.cursor_y(); }
    bool alternateScreen() const override { return screen_.alternate_screen(); }
    void clearDirty() override { screen_.clear_dirty(); }

    void setMaxScrollback(int lines) override { screen_.set_max_scrollback(lines); }
    int maxScrollback() const override { return screen_.max_scrollback(); }
    int historySize() const override { return screen_.history_size(); }
    int historyPosition() const override { return screen_.history_position(); }
    bool viewingHistory() const override { return screen_.viewing_history(); }
    void scrollHistoryUp(int n) override { screen_.scroll_history_up(n); }
    void scrollHistoryDown(int n) override { screen_.scroll_history_down(n); }
    void scrollHistoryTo(int position) override { screen_.scroll_history_to(position); }
    void scrollHistoryToBottom() override { screen_.scroll_history_to_bottom(); }

    int firstLine() const override { return screen_.first_line(); }
    int endLine() const override { return screen_.end_line(); }
    int viewTop() const override { return screen_.view_top(); }
    std::string lineAt(int line) const override { return screen_.line_at(line); }
    std::string textInRange(int startLine, int startCol, int endLine,
                            int endCol) const override {
        return screen_.text_in_range(startLine, startCol, endLine, endCol);
    }

    std::string viewLineText(int y) const override { return screen_.line_text(y); }
    std::vector<std::string> historyLines() const override {
        return screen_.history_lines();
    }

private:
    pyte::Screen screen_;
    pyte::Stream stream_;
};

}  // namespace

std::unique_ptr<VtBackend> createVtBackend(int cols, int rows, int maxScrollback) {
    return std::make_unique<PyteBackend>(cols, rows, maxScrollback);
}

}  // namespace qtpyte
