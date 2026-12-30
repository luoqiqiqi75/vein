#pragma once

#include "terminal_session.h"
#include "../../util/utf8.h"

namespace ve::service {

enum class TerminalKey {
    NONE,
    CHARACTER,
    ENTER,
    BACKSPACE,
    TAB,
    CTRL_C,
    CTRL_U,
    LEFT,
    RIGHT,
    UP,
    DOWN,
    DELETE_KEY,
    HOME,
    END,
    EOF_KEY
};

struct TerminalKeyEvent
{
    TerminalKey key = TerminalKey::NONE;
    char ch = '\0';  // For single-byte ASCII (backward compat)
    std::string chars;  // For multi-byte UTF-8 characters
};

struct TerminalEditResult
{
    std::string output;
    bool redraw = false;
    bool prompt_on_new_line = false;
    bool disconnect = false;
    bool eof = false;
};

class TerminalLineEditor
{
public:
    enum class Mode {
        COOKED,
        CONTROLLED
    };

    explicit TerminalLineEditor(TerminalSession* session, Mode mode = Mode::COOKED)
        : _session(session), _mode(mode)
    {
    }

    void setMode(Mode mode)
    {
        _mode = mode;
    }

    Mode mode() const
    {
        return _mode;
    }

    const std::string& line() const
    {
        return _line;
    }

    size_t cursor() const
    {
        return _cursor;
    }

    // Get display width from cursor to end of line (for ANSI cursor positioning)
    size_t cursorColsToEnd() const
    {
        return utf8::displayWidth(_line, _cursor, _line.size());
    }

    std::string prompt() const
    {
        return _session ? _session->prompt() : std::string("> ");
    }

    std::string renderedLine() const
    {
        return prompt() + _line;
    }

    void clearLine()
    {
        _line.clear();
        _cursor = 0;
        _history_index = -1;
        _history_draft.clear();
    }

    static constexpr std::size_t MAX_LINE_BYTES = 64u * 1024u;

    void appendCooked(char ch)
    {
        if (_line.size() >= MAX_LINE_BYTES) return;
        _line.push_back(ch);
        _cursor = _line.size();
    }

    TerminalEditResult onKey(const TerminalKeyEvent& ev)
    {
        TerminalEditResult out;

        switch (ev.key) {
            case TerminalKey::CHARACTER: {
                // Support both single-byte (ch) and multi-byte (chars) input
                std::string input;
                if (!ev.chars.empty()) {
                    input = ev.chars;
                } else if (ev.ch >= 0x20 && ev.ch < 0x7f) {
                    input = std::string(1, ev.ch);
                }

                if (!input.empty() && _line.size() + input.size() <= MAX_LINE_BYTES) {
                    resetHistoryBrowse();
                    _line.insert(_cursor, input);
                    _cursor += input.size();
                    out.redraw = (_mode == Mode::CONTROLLED);
                }
                return out;
            }

            case TerminalKey::ENTER:
                return submitLine();

            case TerminalKey::BACKSPACE:
                if (_cursor > 0) {
                    resetHistoryBrowse();
                    size_t prev_len = utf8::prevCharByteLen(_line, _cursor);
                    if (prev_len == 0) prev_len = 1;  // fallback: delete one byte
                    _line.erase(_cursor - prev_len, prev_len);
                    _cursor -= prev_len;
                    out.redraw = (_mode == Mode::CONTROLLED);
                }
                return out;

            case TerminalKey::TAB:
                if (_mode == Mode::CONTROLLED) {
                    return completeAtCursor();
                }
                _line.insert(_cursor, 1, '\t');
                ++_cursor;
                return out;

            case TerminalKey::CTRL_C:
                resetHistoryBrowse();
                clearLine();
                out.output = "^C\n";
                prefixOutputIfControlled(out.output);
                out.prompt_on_new_line = true;
                return out;

            case TerminalKey::CTRL_U:
                if (!_line.empty()) {
                    resetHistoryBrowse();
                    _line.erase(0, _cursor);
                    _cursor = 0;
                    out.redraw = (_mode == Mode::CONTROLLED);
                }
                return out;

            case TerminalKey::LEFT:
                if (_mode == Mode::CONTROLLED && _cursor > 0) {
                    size_t prev_len = utf8::prevCharByteLen(_line, _cursor);
                    if (prev_len == 0) prev_len = 1;  // fallback
                    _cursor -= prev_len;
                    out.redraw = true;
                }
                return out;

            case TerminalKey::RIGHT:
                if (_mode == Mode::CONTROLLED && _cursor < _line.size()) {
                    size_t char_len = utf8::charByteLen(_line, _cursor);
                    if (char_len == 0) char_len = 1;  // fallback
                    _cursor += char_len;
                    out.redraw = true;
                }
                return out;

            case TerminalKey::HOME:
                if (_mode == Mode::CONTROLLED && _cursor != 0) {
                    _cursor = 0;
                    out.redraw = true;
                }
                return out;

            case TerminalKey::END:
                if (_mode == Mode::CONTROLLED && _cursor != _line.size()) {
                    _cursor = _line.size();
                    out.redraw = true;
                }
                return out;

            case TerminalKey::DELETE_KEY:
                if (_mode == Mode::CONTROLLED && _cursor < _line.size()) {
                    resetHistoryBrowse();
                    size_t char_len = utf8::charByteLen(_line, _cursor);
                    if (char_len == 0) char_len = 1;  // fallback
                    _line.erase(_cursor, char_len);
                    out.redraw = true;
                }
                return out;

            case TerminalKey::UP:
                if (_mode == Mode::CONTROLLED && browseHistory(-1)) {
                    out.redraw = true;
                }
                return out;

            case TerminalKey::DOWN:
                if (_mode == Mode::CONTROLLED && browseHistory(1)) {
                    out.redraw = true;
                }
                return out;

            case TerminalKey::EOF_KEY:
                out.eof = true;
                out.disconnect = true;
                return out;

            case TerminalKey::NONE:
                return out;
        }

        return out;
    }

private:
    // CONTROLLED mode keeps prompt+input on one terminal row (\r redraw). Any printed
    // output must start with a newline so it does not append to that row (e.g. ls).
    void prefixOutputIfControlled(std::string& text) const
    {
        if (_mode == Mode::CONTROLLED && !text.empty() && text.front() != '\n') {
            text.insert(text.begin(), '\n');
        }
    }

    static std::string commonPrefix(const std::vector<std::string>& items)
    {
        if (items.empty()) {
            return {};
        }

        std::string prefix = items.front();
        for (size_t i = 1; i < items.size(); ++i) {
            size_t j = 0;
            while (j < prefix.size() && j < items[i].size() && prefix[j] == items[i][j]) {
                ++j;
            }
            prefix.resize(j);
        }
        return prefix;
    }

    static std::string formatMatches(const std::vector<std::string>& matches)
    {
        if (matches.empty()) {
            return {};
        }

        std::string out = "\n";
        for (const auto& match : matches) {
            out += "  " + match + "\n";
        }
        return out;
    }

    void resetHistoryBrowse()
    {
        _history_index = -1;
        _history_draft.clear();
    }

    bool browseHistory(int direction)
    {
        if (!_session) {
            return false;
        }

        const auto& hist = _session->history();
        if (hist.empty()) {
            return false;
        }

        if (direction < 0) {
            if (_history_index < 0) {
                _history_draft = _line;
                _history_index = static_cast<int>(hist.size()) - 1;
            } else if (_history_index > 0) {
                --_history_index;
            }
        } else {
            if (_history_index < 0) {
                return false;
            }
            if (_history_index + 1 < static_cast<int>(hist.size())) {
                ++_history_index;
            } else {
                _history_index = -1;
                _line = _history_draft;
                _cursor = _line.size();
                _history_draft.clear();
                return true;
            }
        }

        _line = hist[static_cast<size_t>(_history_index)];
        _cursor = _line.size();
        return true;
    }

    TerminalEditResult completeAtCursor()
    {
        TerminalEditResult out;
        if (!_session) {
            return out;
        }

        std::string head = _line.substr(0, _cursor);
        auto matches = _session->complete(head);
        if (matches.empty()) {
            return out;
        }

        size_t word_start = head.find_last_of(" \t");
        size_t replace_from = (word_start == std::string::npos) ? 0 : (word_start + 1);
        std::string prefix = head.substr(replace_from);
        std::string common = commonPrefix(matches);

        if (common.size() > prefix.size() && common.compare(0, prefix.size(), prefix) == 0) {
            std::string suffix = common.substr(prefix.size());
            _line.insert(_cursor, suffix);
            _cursor += suffix.size();
        }

        bool is_first_word = (word_start == std::string::npos);
        bool single_match = (matches.size() == 1);
        bool ends_with_slash = !matches[0].empty() && matches[0].back() == '/';

        if (single_match && is_first_word && !ends_with_slash) {
            if (_cursor == _line.size() || _line[_cursor] != ' ') {
                _line.insert(_cursor, 1, ' ');
                ++_cursor;
            }
        }

        if (matches.size() > 1) {
            out.output = formatMatches(matches);
        }
        out.redraw = true;
        return out;
    }

    bool applySubmittedTabs(std::string& match_output)
    {
        if (!_session) {
            return false;
        }

        bool had_tab = false;
        std::string current;
        current.reserve(_line.size() + 16);

        for (char ch : _line) {
            if (ch != '\t') {
                current.push_back(ch);
                continue;
            }

            had_tab = true;
            auto matches = _session->complete(current);
            if (matches.empty()) {
                continue;
            }

            size_t word_start = current.find_last_of(" \t");
            std::string prefix = (word_start == std::string::npos) ? current : current.substr(word_start + 1);
            std::string common = commonPrefix(matches);
            if (common.size() > prefix.size() && common.compare(0, prefix.size(), prefix) == 0) {
                current += common.substr(prefix.size());
            }

            bool is_first_word = (word_start == std::string::npos);
            bool single_match = (matches.size() == 1);
            bool ends_with_slash = !matches[0].empty() && matches[0].back() == '/';

            if (single_match && is_first_word && !ends_with_slash) {
                current.push_back(' ');
            } else if (matches.size() > 1) {
                match_output += formatMatches(matches);
            }
        }

        if (!had_tab) {
            return false;
        }

        _line = std::move(current);
        _cursor = _line.size();
        return true;
    }

    TerminalEditResult submitLine()
    {
        TerminalEditResult out;

        if (_line.empty()) {
            out.prompt_on_new_line = true;
            return out;
        }

        if (_mode == Mode::COOKED) {
            std::string match_output;
            if (applySubmittedTabs(match_output)) {
                out.output = std::move(match_output);
                out.prompt_on_new_line = true;
                return out;
            }
        }

        std::string line = std::move(_line);
        clearLine();

        std::string result = _session ? _session->execute(line) : std::string{};
        if (!result.empty()) {
            out.output = std::move(result);
            if (out.output.back() != '\n') {
                out.output.push_back('\n');
            }
            prefixOutputIfControlled(out.output);
        }

        if (_session && _session->shouldQuit()) {
            out.disconnect = true;
            return out;
        }

        out.prompt_on_new_line = true;
        return out;
    }

private:
    TerminalSession* _session = nullptr;
    Mode _mode = Mode::COOKED;
    std::string _line;
    size_t _cursor = 0;
    int _history_index = -1;
    std::string _history_draft;
};

} // namespace ve::service
