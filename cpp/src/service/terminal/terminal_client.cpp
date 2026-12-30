// terminal_client.cpp — local REPL and remote TCP console input
#include "terminal_client.h"
#include "terminal_display.h"
#include "ve/core/data.h"
#include "ve/core/log.h"
#include "../../util/transport/runtime.h"

#ifdef _WIN32
#  include <windows.h>
#else
#  include <cerrno>
#  include <poll.h>
#  include <sys/select.h>
#  include <termios.h>
#  include <unistd.h>
#endif

namespace ve::service {
namespace {

struct Console {
#ifdef _WIN32
    HANDLE stdin_handle = INVALID_HANDLE_VALUE;
    HANDLE stdout_handle = INVALID_HANDLE_VALUE;
    DWORD stdin_mode = 0;
    DWORD stdout_mode = 0;
    UINT stdin_cp = 0;
    UINT stdout_cp = 0;
    bool restore_stdin_mode = false;
    bool restore_stdout_mode = false;
    bool restore_codepage = false;
#else
    termios stdin_mode{};
    bool restore_stdin_mode = false;
#endif

    ~Console()
    {
#ifdef _WIN32
        if (restore_codepage) {
            SetConsoleCP(stdin_cp);
            SetConsoleOutputCP(stdout_cp);
        }
        if (restore_stdin_mode && stdin_handle != INVALID_HANDLE_VALUE) {
            SetConsoleMode(stdin_handle, stdin_mode);
        }
        if (restore_stdout_mode && stdout_handle != INVALID_HANDLE_VALUE) {
            SetConsoleMode(stdout_handle, stdout_mode);
        }
#else
        if (restore_stdin_mode) {
            tcsetattr(STDIN_FILENO, TCSANOW, &stdin_mode);
        }
#endif
    }
};

static bool prepareStdioConsole(Console& state)
{
#ifdef _WIN32
    state.stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
    state.stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (state.stdin_handle == INVALID_HANDLE_VALUE || state.stdout_handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD input_mode = 0;
    if (!GetConsoleMode(state.stdin_handle, &input_mode)) return false;

    // Save original code pages
    state.stdin_cp = GetConsoleCP();
    state.stdout_cp = GetConsoleOutputCP();
    state.restore_codepage = true;

    // Set console input/output code page to UTF-8
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);

    state.stdin_mode = input_mode;
    state.restore_stdin_mode = true;

    DWORD raw_input = input_mode;
    raw_input &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    // Keep ENABLE_WINDOW_INPUT to allow IME events
    raw_input |= ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    if (!SetConsoleMode(state.stdin_handle, raw_input)) {
        state.restore_stdin_mode = false;
        return false;
    }

    DWORD output_mode = 0;
    if (GetConsoleMode(state.stdout_handle, &output_mode)) {
        state.stdout_mode = output_mode;
        DWORD vt_output = output_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        if (SetConsoleMode(state.stdout_handle, vt_output)) {
            state.restore_stdout_mode = true;
        }
    }
    return true;
#else
    if (!isatty(STDIN_FILENO)) {
        return false;
    }

    if (tcgetattr(STDIN_FILENO, &state.stdin_mode) != 0) {
        return false;
    }
    state.restore_stdin_mode = true;

    termios raw = state.stdin_mode;
    raw.c_iflag &= ~(ICRNL | IXON);
    raw.c_lflag &= ~(ECHO | ICANON | ISIG);
    // Bound reads for incomplete escape and UTF-8 sequences.
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
        state.restore_stdin_mode = false;
        return false;
    }
    return true;
#endif
}

static TerminalKeyEvent readStdioKey()
{
#ifdef _WIN32
    // Use ReadConsoleInput to support IME (Chinese input)
    HANDLE hStdin = GetStdHandle(STD_INPUT_HANDLE);
    INPUT_RECORD irInBuf;
    DWORD cNumRead;

    if (!ReadConsoleInputW(hStdin, &irInBuf, 1, &cNumRead) || cNumRead == 0) {
        return {TerminalKey::EOF_KEY};
    }

    if (irInBuf.EventType != KEY_EVENT || !irInBuf.Event.KeyEvent.bKeyDown) {
        return {};  // Ignore key-up events and non-key events
    }

    const KEY_EVENT_RECORD& keyEvent = irInBuf.Event.KeyEvent;
    WCHAR wch = keyEvent.uChar.UnicodeChar;
    WORD vk = keyEvent.wVirtualKeyCode;

    // Handle special keys (no Unicode character)
    if (wch == 0) {
        switch (vk) {
            case VK_UP: return {TerminalKey::UP};
            case VK_DOWN: return {TerminalKey::DOWN};
            case VK_LEFT: return {TerminalKey::LEFT};
            case VK_RIGHT: return {TerminalKey::RIGHT};
            case VK_HOME: return {TerminalKey::HOME};
            case VK_END: return {TerminalKey::END};
            case VK_DELETE: return {TerminalKey::DELETE_KEY};
            default: return {};
        }
    }

    // Handle control characters
    if (wch == L'\r') return {TerminalKey::ENTER};
    if (wch == L'\t') return {TerminalKey::TAB};
    if (wch == 0x08) return {TerminalKey::BACKSPACE};
    if (wch == 0x03) return {TerminalKey::CTRL_C};
    if (wch == 0x15) return {TerminalKey::CTRL_U};
    if (wch == 0x1A) return {TerminalKey::EOF_KEY};

    // Convert Unicode (UTF-16) to UTF-8
    if (wch >= 0x20) {
        char utf8_buf[8];
        int len = WideCharToMultiByte(CP_UTF8, 0, &wch, 1, utf8_buf, sizeof(utf8_buf), nullptr, nullptr);
        if (len > 0) {
            TerminalKeyEvent ev;
            ev.key = TerminalKey::CHARACTER;
            ev.chars = std::string(utf8_buf, len);
            if (len == 1) {
                ev.ch = utf8_buf[0];
            }
            return ev;
        }
    }

    return {};
#else
    unsigned char ch = 0;
    ssize_t n = ::read(STDIN_FILENO, &ch, 1);
    if (n <= 0) {
        return {TerminalKey::EOF_KEY};
    }

    if (ch == '\n' || ch == '\r') return {TerminalKey::ENTER};
    if (ch == '\t') return {TerminalKey::TAB};
    if (ch == 0x7F || ch == 0x08) return {TerminalKey::BACKSPACE};
    if (ch == 0x03) return {TerminalKey::CTRL_C};
    if (ch == 0x15) return {TerminalKey::CTRL_U};
    if (ch == 0x04) return {TerminalKey::EOF_KEY};

    if (ch == 0x1B) {
        unsigned char seq1 = 0;
        unsigned char seq2 = 0;
        if (::read(STDIN_FILENO, &seq1, 1) <= 0) {
            return {};
        }
        if (seq1 == '[') {
            if (::read(STDIN_FILENO, &seq2, 1) <= 0) {
                return {};
            }
            switch (seq2) {
                case 'A': return {TerminalKey::UP};
                case 'B': return {TerminalKey::DOWN};
                case 'C': return {TerminalKey::RIGHT};
                case 'D': return {TerminalKey::LEFT};
                case 'H': return {TerminalKey::HOME};
                case 'F': return {TerminalKey::END};
                case '3': {
                    unsigned char tilde = 0;
                    if (::read(STDIN_FILENO, &tilde, 1) > 0 && tilde == '~') {
                        return {TerminalKey::DELETE_KEY};
                    }
                    return {};
                }
                default: return {};
            }
        }
        return {};
    }

    // ASCII single-byte
    if (ch >= 0x20 && ch < 0x7F) {
        TerminalKeyEvent ev;
        ev.key = TerminalKey::CHARACTER;
        ev.ch = static_cast<char>(ch);
        ev.chars = std::string(1, ev.ch);
        return ev;
    }

    // UTF-8 multi-byte: read continuation bytes
    if (ch >= 0x80) {
        size_t len = 0;
        if ((ch & 0xE0) == 0xC0) len = 2;
        else if ((ch & 0xF0) == 0xE0) len = 3;
        else if ((ch & 0xF8) == 0xF0) len = 4;
        else return {};  // Invalid lead byte

        std::string utf8_char(1, static_cast<char>(ch));
        for (size_t i = 1; i < len; ++i) {
            unsigned char cont = 0;
            if (::read(STDIN_FILENO, &cont, 1) <= 0 || (cont & 0xC0) != 0x80) {
                return {};  // Invalid continuation byte
            }
            utf8_char.push_back(static_cast<char>(cont));
        }

        TerminalKeyEvent ev;
        ev.key = TerminalKey::CHARACTER;
        ev.chars = std::move(utf8_char);
        return ev;
    }

    return {};
#endif
}

static bool pollStdioKey(TerminalKeyEvent& out_event, int timeout_ms)
{
#ifdef _WIN32
    HANDLE hStdin = GetStdHandle(STD_INPUT_HANDLE);
    DWORD waitResult = WaitForSingleObject(hStdin, timeout_ms);
    if (waitResult == WAIT_OBJECT_0) {
        out_event = readStdioKey();
        return out_event.key != TerminalKey::NONE;
    }
    return false;
#else
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);

    timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    int rc = ::select(STDIN_FILENO + 1, &rfds, nullptr, nullptr, &tv);
    if (rc <= 0 || !FD_ISSET(STDIN_FILENO, &rfds)) {
        return false;
    }

    out_event = readStdioKey();
    return out_event.key != TerminalKey::NONE;
#endif
}

static std::string keyEventToBytes(const TerminalKeyEvent& ev)
{
    switch (ev.key) {
        case TerminalKey::CHARACTER:
            if (!ev.chars.empty()) {
                return ev.chars;
            }
            if (ev.ch >= 0x20 && ev.ch < 0x7f) {
                return std::string(1, ev.ch);
            }
            return {};
        case TerminalKey::ENTER:
            return "\r";
        case TerminalKey::BACKSPACE:
            return "\b";
        case TerminalKey::TAB:
            return "\t";
        case TerminalKey::CTRL_C:
            return std::string(1, '\x03');
        case TerminalKey::CTRL_U:
            return std::string(1, '\x15');
        case TerminalKey::EOF_KEY:
            return std::string(1, '\x04');
        case TerminalKey::LEFT:
            return "\x1b[D";
        case TerminalKey::RIGHT:
            return "\x1b[C";
        case TerminalKey::UP:
            return "\x1b[A";
        case TerminalKey::DOWN:
            return "\x1b[B";
        case TerminalKey::DELETE_KEY:
            return "\x1b[3~";
        case TerminalKey::HOME:
            return "\x1b[H";
        case TerminalKey::END:
            return "\x1b[F";
        case TerminalKey::NONE:
            return {};
    }
    return {};
}

// Redirected stdin can stay open without producing a complete line. Read only
// available bytes, so a stop request or peer disconnect also ends a partial line.
enum class Input { Idle, Line, End, Error };

static Input readLine(std::string& pending, std::string& line)
{
    for (;;) {
        char ch;
#ifdef _WIN32
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        if (!input || input == INVALID_HANDLE_VALUE) return Input::End;
        if (GetFileType(input) == FILE_TYPE_PIPE) {
            DWORD available = 0;
            if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr)) {
                if (GetLastError() != ERROR_BROKEN_PIPE) return Input::Error;
                if (pending.empty()) return Input::End;
                line.swap(pending);
                return Input::Line;
            }
            if (!available) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                return Input::Idle;
            }
        }
        DWORD n = 0;
        if (!ReadFile(input, &ch, 1, &n, nullptr) && GetLastError() != ERROR_BROKEN_PIPE)
            return Input::Error;
#else
        pollfd input{STDIN_FILENO, POLLIN, 0};
        const int ready = ::poll(&input, 1, 20);
        if (!ready || (ready < 0 && errno == EINTR)) return Input::Idle;
        if (ready < 0) return Input::Error;
        const auto n = ::read(STDIN_FILENO, &ch, 1);
        if (n < 0) return errno == EINTR || errno == EAGAIN ? Input::Idle : Input::Error;
#endif
        if (!n && pending.empty()) return Input::End;
        if (!n || ch == '\n') {
            if (!pending.empty() && pending.back() == '\r') pending.pop_back();
            line.swap(pending);
            return Input::Line;
        }
        if (pending.size() >= TerminalLineEditor::MAX_LINE_BYTES) return Input::Error;
        pending += ch;
    }
}

} // namespace

struct TerminalStdioClient::Private
{
    Private(Data* root, const Data* config)
        : options(config), session(root, options) {}

    TerminalSession::Options options;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::string output;
    TerminalSession session;
};

TerminalStdioClient::TerminalStdioClient(Data* root, const Data* config)
    : _p(std::make_unique<Private>(root ? root : data::root(), config))
{
    _p->session.setAsyncOutput([this](const std::string& text) {
        std::lock_guard lock(_p->mutex);
        _p->output += text;
    });
}

TerminalStdioClient::~TerminalStdioClient() = default;

int TerminalStdioClient::run()
{
    Console console;
    const bool raw = prepareStdioConsole(console);
    TerminalLineEditor editor(&_p->session, raw ? TerminalLineEditor::Mode::CONTROLLED
                                               : TerminalLineEditor::Mode::COOKED);
    if (_p->options.banner) std::cout << banner();
    if (_p->options.title) std::cout << title();
    std::cout << '\n' << editor.renderedLine() << std::flush;

    // Only the input thread touches the editor, including prompt redraws.
    auto redraw = [&](bool new_line) {
        std::cout << renderEditorLine(editor, new_line, raw) << std::flush;
    };
    auto flush = [&](bool show_prompt) {
        std::string output;
        {
            std::lock_guard lock(_p->mutex);
            output.swap(_p->output);
        }
        if (output.empty()) return;
        if (raw) std::cout << "\r\x1b[K";
        std::cout << output;
        if (output.back() != '\n') std::cout << '\n';
        if (show_prompt) redraw(false);
        else std::cout.flush();
    };

    int code = 0;
    std::string pending;
    while (!_p->stop) {
        flush(true);
        TerminalKeyEvent ev;
        if (raw) {
            if (!pollStdioKey(ev, 50)) continue;
        } else {
            std::string line;
            auto result = readLine(pending, line);
            if (result == Input::Idle) continue;
            if (result == Input::Error) { code = -1; break; }
            if (result == Input::End) break;
            editor.clearLine();
            for (char ch : line) editor.appendCooked(ch);
            ev.key = TerminalKey::ENTER;
        }
        auto result = editor.onKey(ev);
        std::cout << result.output;
        if (result.eof && result.output.empty()) std::cout << '\n';
        if (result.prompt_on_new_line || result.redraw) redraw(result.prompt_on_new_line);
        else std::cout.flush();
        if (result.disconnect || result.eof) break;
    }
    _p->session.waitAsync();
    flush(false);
    return code;
}

void TerminalStdioClient::requestStop() { _p->stop = true; }

struct TerminalTcpClient::Private
{
    Data* node = nullptr;
    std::string host;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    transport::TcpClient client;
};

TerminalTcpClient::TerminalTcpClient(Data* node) : _p(std::make_unique<Private>())
{
    _p->node = node;
    _p->host = node->get("config/host").toString("127.0.0.1");

    int port = node->get("config/port").toInt(10000);
    _p->port = static_cast<uint16_t>(port > 0 && port <= 65535 ? port : 10000);

    int connect_timeout_ms = node->get("config/connect_timeout_ms").toInt(2000);
    if (connect_timeout_ms <= 0) connect_timeout_ms = 2000;
    _p->client.setConnectTimeoutMs(connect_timeout_ms);

    node->set("runtime/host", _p->host);
    node->set("runtime/port", static_cast<int>(_p->port));
    node->set("runtime/connected", false);
    node->set("runtime/last_error", "");
}

TerminalTcpClient::~TerminalTcpClient() = default;

int TerminalTcpClient::run()
{
    auto& state = *_p;
    if (state.stop) return 0;
    Console console;
    const bool raw = prepareStdioConsole(console);
    state.client.onMessage = [](std::string_view text) {
#ifdef _WIN32
        // The server already sends CRLF. Preserve the byte stream even when
        // a CRLF pair arrives in two separate reads.
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
#else
        std::cout.write(text.data(), static_cast<std::streamsize>(text.size()));
        std::cout.flush();
#endif
    };
    state.client.onDisconnect = [&state](int, const std::string& message) {
        if (!state.stop) state.node->set("runtime/last_error", message);
    };

    std::string error;
    if (!state.client.connect(state.host, state.port, &error)) {
        if (error.empty()) error = "connect failed";
        state.node->set("runtime/last_error", error);
        veLogE << "[ve/service/terminal/client] connect failed: " << state.host << ":" << state.port << " (" << error << ")";
        return 1;
    }
    state.node->set("runtime/connected", true);
    state.client.send(std::string("\xFF\xFD\x01", 3));

    int code = 0;
    std::string pending;
    while (!state.stop && state.client.isConnected()) {
        if (raw) {
            TerminalKeyEvent ev;
            if (!pollStdioKey(ev, 50)) continue;
            auto bytes = keyEventToBytes(ev);
            if (!bytes.empty()) state.client.send(std::move(bytes));
        } else {
            std::string line;
            auto result = readLine(pending, line);
            if (result == Input::Idle) continue;
            if (result == Input::Error) { code = 1; break; }
            if (result == Input::End) break;
            state.client.send(line + "\r");
        }
    }
    state.client.stop();
    state.node->set("runtime/connected", false);
    return code;
}

void TerminalTcpClient::requestStop() { _p->stop = true; }

} // namespace ve::service
