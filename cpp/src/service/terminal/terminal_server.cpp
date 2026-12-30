// terminal_server.cpp — TCP REPL server
//
// Each connection owns its session, editor and event loop.

#include "terminal_server.h"
#include "terminal_display.h"
#include "terminal_session.h"
#include "ve/core/data.h"
#include "../../util/server_util.h"
#include "../../util/transport/runtime.h"

namespace ve {
namespace service {

static std::string toTcpText(const std::string& text)
{
    std::string out;
    out.reserve(text.size() + 16);
    for (char ch : text) {
        if (ch == '\n') {
            out += "\r\n";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

struct TcpDecodeState
{
    int iac_state = 0;
    std::string esc_seq;
    bool prev_cr = false;
};

static bool consumeTelnetByte(TcpDecodeState& state, uint8_t ch)
{
    if (state.iac_state == 1) {
        if (ch >= 0xFB && ch <= 0xFE) {
            state.iac_state = 2;
            return true;
        }
        state.iac_state = 0;
        return true;
    }
    if (state.iac_state == 2) {
        state.iac_state = 0;
        return true;
    }
    if (ch == 0xFF) {
        state.iac_state = 1;
        return true;
    }
    return false;
}

static bool decodeEscapedTcpKey(TcpDecodeState& state, uint8_t ch, TerminalKeyEvent& ev)
{
    if (state.esc_seq.empty()) {
        if (ch == 0x1B) {
            state.esc_seq.push_back(static_cast<char>(ch));
            return true;
        }
        return false;
    }

    state.esc_seq.push_back(static_cast<char>(ch));
    const std::string& seq = state.esc_seq;

    if (seq == "\x1b[" || seq == "\x1bO" || seq == "\x1b[3") {
        return true;
    }

    if (seq == "\x1b[A") {
        ev.key = TerminalKey::UP;
    } else if (seq == "\x1b[B") {
        ev.key = TerminalKey::DOWN;
    } else if (seq == "\x1b[C") {
        ev.key = TerminalKey::RIGHT;
    } else if (seq == "\x1b[D") {
        ev.key = TerminalKey::LEFT;
    } else if (seq == "\x1b[H" || seq == "\x1bOH") {
        ev.key = TerminalKey::HOME;
    } else if (seq == "\x1b[F" || seq == "\x1bOF") {
        ev.key = TerminalKey::END;
    } else if (seq == "\x1b[3~") {
        ev.key = TerminalKey::DELETE_KEY;
    }

    state.esc_seq.clear();
    return true;
}

// ============================================================================
// Per-connection state: TerminalSession + line-editing buffer
// ============================================================================

struct ConnectionState {
    std::unique_ptr<TerminalSession> session;
    std::unique_ptr<TerminalLineEditor> editor;
    std::unique_ptr<EventLoop> loop;
    std::atomic<bool> connected{true};
    TcpDecodeState decode;
    bool server_controls_input = false;
    bool use_ansi = true;  // false for AI mode

    // UTF-8 multi-byte accumulator for TCP input
    std::string utf8_buf;
    size_t utf8_expected = 0;  // total bytes expected for current character

    void waitAsync() { session->waitAsync(); }
};

// ============================================================================
// TerminalReplServer::Private
// ============================================================================

struct TerminalReplServer::Private
{
    Data*       node = nullptr;
    Data*       root = nullptr;
    std::string host = "0.0.0.0";
    uint16_t    port = 10000;
    TerminalSession::Options options;

    transport::TcpServer server{serverRuntime().nextLoop()};
    ConnectionLoopCleanup loopCleanup{"terminal.cleanup"};
    std::mutex mtx;
    std::unordered_map<std::size_t, std::shared_ptr<ConnectionState>> connections;
    std::atomic<int> connCount{0};

    void send(const std::weak_ptr<ConnectionState>& weak_state,
              const std::weak_ptr<hv::SocketChannel>& weak_ch, std::string text,
              bool disconnect = false)
    {
        sendIfConnected(weak_state, [&] {
            server.send(weak_ch, std::move(text), disconnect);
        });
    }

    void retire(std::shared_ptr<ConnectionState> state)
    {
        if (!state || !state->connected.exchange(false, std::memory_order_acq_rel)) return;
        loopCleanup.retire(std::move(state));
    }

    void stopConnections(bool wait)
    {
        std::vector<std::shared_ptr<ConnectionState>> states;
        {
            std::lock_guard<std::mutex> lock(mtx);
            states.reserve(connections.size());
            for (auto& [_, state] : connections) states.push_back(state);
            connections.clear();
        }
        for (auto& state : states) retire(std::move(state));
        if (!states.empty())
            connCount.fetch_sub(static_cast<int>(states.size()), std::memory_order_relaxed);
        if (wait) loopCleanup.drain();
    }
};

// ============================================================================
// TerminalServer
// ============================================================================

TerminalReplServer::TerminalReplServer(Data* node) : _p(std::make_unique<Private>())
{
    _p->node = node;
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0)); // default stop

    _p->options = TerminalSession::Options(node->find("config"));
}

TerminalReplServer::~TerminalReplServer()
{
    stop();
}

bool TerminalReplServer::start()
{
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto key = connectionKey(ch);
        auto cs = std::make_shared<ConnectionState>();
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;

        cs->session = std::make_unique<TerminalSession>(_p->root, _p->options);
        cs->use_ansi = _p->options.prompt_color;  // AI mode: no ANSI escape codes

        if (Data* tcp_cfg = _p->node ? _p->node->find("config/tcp") : nullptr) {
            cs->server_controls_input = tcp_cfg->get("server_line_echo").toBool(false);
        }
        cs->editor = std::make_unique<TerminalLineEditor>(
            cs->session.get(),
            cs->server_controls_input ? TerminalLineEditor::Mode::CONTROLLED : TerminalLineEditor::Mode::COOKED
        );
        cs->loop = std::make_unique<EventLoop>("terminal." + std::to_string(key));
        if (!cs->loop->start()) {
            ch->close(false);
            return;
        }

        std::string welcome;
        if (_p->options.banner) welcome += banner();
        if (_p->options.title) welcome += title();
        welcome = toTcpText(welcome + cs->editor->renderedLine());

        // Wire async command output for this connection
        std::weak_ptr<ConnectionState> weak_state = cs;
        cs->session->setAsyncOutput([this, weak_state, weak_ch](const std::string& text) {
            auto cs = weak_state.lock();
            if (!cs || !cs->connected.load(std::memory_order_acquire)) return;
            cs->loop->post([this, weak_state, weak_ch, text] {
                auto cs = weak_state.lock();
                if (!cs || !cs->connected.load(std::memory_order_acquire)) return;

                std::string out;
                if (cs->use_ansi) out += "\r\x1b[K";
                out += toTcpText(text);
                out += renderEditorLine(*cs->editor, false, cs->use_ansi);
                _p->send(weak_state, weak_ch, std::move(out));
            });
        });

        int count = 0;
        {
            std::lock_guard<std::mutex> lock(_p->mtx);
            _p->connections[key] = std::move(cs);
            count = _p->connCount.fetch_add(1, std::memory_order_relaxed) + 1;
        }
        _p->node->set("runtime/connections", count);

        if (!welcome.empty()) {
            ch->write(welcome.data(), static_cast<int>(welcome.size()));
        }
    };

    _p->server.onMessage = [this](const hv::SocketChannelPtr& ch, std::string_view data) {
        auto key = connectionKey(ch);
        std::shared_ptr<ConnectionState> cs;
        {
            std::lock_guard<std::mutex> lock(_p->mtx);
            auto it = _p->connections.find(key);
            if (it != _p->connections.end()) cs = it->second;
        }
        if (!cs) return;

        std::weak_ptr<ConnectionState> weak_state = cs;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        cs->loop->post([this, weak_state, weak_ch, input = std::string(data)]() mutable {
            auto cs = weak_state.lock();
            if (!cs || !cs->connected.load(std::memory_order_acquire)) return;

            auto flushResult = [this, weak_state, weak_ch, cs](const TerminalEditResult& result) -> bool {
                if (!result.output.empty()) {
                    _p->send(weak_state, weak_ch, toTcpText(result.output));
                }
                if (result.disconnect) {
                    _p->send(weak_state, weak_ch, {}, true);
                    return true;
                }
                if (result.prompt_on_new_line) {
                    _p->send(weak_state, weak_ch,
                             toTcpText(renderEditorLine(*cs->editor, true, cs->use_ansi)));
                } else if (result.redraw && cs->server_controls_input) {
                    _p->send(weak_state, weak_ch,
                             renderEditorLine(*cs->editor, false, cs->use_ansi));
                }
                return false;
            };

            for (uint8_t ch : input) {
                if (consumeTelnetByte(cs->decode, ch)) {
                    if (!cs->server_controls_input) {
                        cs->server_controls_input = true;
                        cs->editor->setMode(TerminalLineEditor::Mode::CONTROLLED);
                    }
                    continue;
                }
                if (ch == '\n' && cs->decode.prev_cr) {
                    cs->decode.prev_cr = false;
                    continue;
                }
                cs->decode.prev_cr = (ch == '\r');

                TerminalKeyEvent ev;
                if (decodeEscapedTcpKey(cs->decode, ch, ev)) {
                    if (cs->server_controls_input && ev.key != TerminalKey::NONE) {
                        if (flushResult(cs->editor->onKey(ev))) {
                            return;
                        }
                    }
                    continue;
                }
                if (!cs->decode.esc_seq.empty()) {
                    continue;
                }

                if (ch == '\r' || ch == '\n') {
                    if (flushResult(cs->editor->onKey({TerminalKey::ENTER}))) {
                        return;
                    }
                } else if (ch == 0x7F || ch == 0x08) {
                    if (flushResult(cs->editor->onKey({TerminalKey::BACKSPACE}))) {
                        return;
                    }
                } else if (ch == 0x03) {
                    if (flushResult(cs->editor->onKey({TerminalKey::CTRL_C}))) {
                        return;
                    }
                } else if (ch == 0x04) {
                    if (flushResult(cs->editor->onKey({TerminalKey::EOF_KEY}))) {
                        return;
                    }
                } else if (ch == 0x09) {
                    if (flushResult(cs->editor->onKey({TerminalKey::TAB}))) {
                        return;
                    }
                } else if (ch == 0x15) {
                    if (flushResult(cs->editor->onKey({TerminalKey::CTRL_U}))) {
                        return;
                    }
                } else if (ch >= 0x20 && ch < 0x7F) {
                    // ASCII single-byte character
                    if (cs->server_controls_input) {
                        TerminalKeyEvent ev;
                        ev.key = TerminalKey::CHARACTER;
                        ev.ch = static_cast<char>(ch);
                        ev.chars = std::string(1, ev.ch);
                        if (flushResult(cs->editor->onKey(ev))) {
                            return;
                        }
                    } else {
                        cs->editor->appendCooked(static_cast<char>(ch));
                    }
                } else if (ch >= 0x80) {
                    // UTF-8 multi-byte character
                    if (cs->utf8_buf.empty()) {
                        // Start of new UTF-8 sequence
                        cs->utf8_buf.push_back(static_cast<char>(ch));
                        if ((ch & 0xE0) == 0xC0) cs->utf8_expected = 2;
                        else if ((ch & 0xF0) == 0xE0) cs->utf8_expected = 3;
                        else if ((ch & 0xF8) == 0xF0) cs->utf8_expected = 4;
                        else {
                            // Invalid lead byte
                            cs->utf8_buf.clear();
                            cs->utf8_expected = 0;
                        }
                    } else {
                        // Continuation byte
                        if ((ch & 0xC0) == 0x80) {
                            cs->utf8_buf.push_back(static_cast<char>(ch));
                            if (cs->utf8_buf.size() >= cs->utf8_expected) {
                                // Complete UTF-8 character
                                if (cs->server_controls_input) {
                                    TerminalKeyEvent ev;
                                    ev.key = TerminalKey::CHARACTER;
                                    ev.chars = std::move(cs->utf8_buf);
                                    cs->utf8_buf.clear();
                                    cs->utf8_expected = 0;
                                    if (flushResult(cs->editor->onKey(ev))) {
                                        return;
                                    }
                                } else {
                                    for (char c : cs->utf8_buf) {
                                        cs->editor->appendCooked(c);
                                    }
                                    cs->utf8_buf.clear();
                                    cs->utf8_expected = 0;
                                }
                            }
                        } else {
                            // Invalid continuation byte
                            cs->utf8_buf.clear();
                            cs->utf8_expected = 0;
                        }
                    }
                }
            }
        });
    };

    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        auto key = connectionKey(ch);
        std::shared_ptr<ConnectionState> state;
        {
            std::lock_guard<std::mutex> lock(_p->mtx);
            auto it = _p->connections.find(key);
            if (it != _p->connections.end()) {
                state = std::move(it->second);
                _p->connections.erase(it);
            }
        }
        if (state) {
            _p->retire(std::move(state));
            const int count = _p->connCount.fetch_sub(1, std::memory_order_relaxed) - 1;
            _p->node->set("runtime/connections", count);
        }
    };

    if (!_p->server.start(_p->host, _p->port)) {
        _p->node->set("runtime/listening", false);
        _p->node->set("runtime/connections", 0);
        return false;
    }
    const uint16_t bound = _p->server.localPort();
    _p->node->set("runtime/host", _p->host);
    _p->node->set("runtime/port", static_cast<int>(bound ? bound : _p->port));
    _p->node->set("runtime/listening", true);
    _p->node->set("runtime/connections", 0);
    return true;
}

void TerminalReplServer::stop(bool wait)
{
    const bool was_running = _p->server.isRunning();
    _p->server.stop();
    _p->stopConnections(wait);
    if (was_running) {
        _p->node->set("runtime/listening", false);
        _p->node->set("runtime/connections", 0);
    }
}

} // namespace service
} // namespace ve
