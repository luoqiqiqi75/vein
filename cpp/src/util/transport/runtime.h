// runtime.h — internal libhv transport primitives for Vein services.
//
// Private transport implementation.
// Keeps all libhv headers and OS-socket details out of ve::core.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/hlog.h>
#include <hv/hloop.h>
#include <hv/hsocket.h>
#include <hv/EventLoopThread.h>
#include <hv/EventLoopThreadPool.h>
#include <hv/TcpServer.h>
#include <hv/TcpClient.h>
#include <hv/UdpServer.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#ifdef DELETE
#undef DELETE
#endif
#ifdef ERROR
#undef ERROR
#endif

#include "../../../platform/os.h"

#include <cctype>
#include <cstring>

namespace ve::transport {

inline void silenceLog()
{
    static std::once_flag once;
    std::call_once(once, [] { hlog_disable(); });
}

inline uint16_t socketLocalPort(int fd) noexcept
{
    if (fd < 0) return 0;
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return 0;
    if (ss.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(&ss)->sin_port);
    }
    if (ss.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_port);
    }
    return 0;
}

inline bool iequals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i]))
            != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

template<typename Fn>
inline auto runSync(const hv::EventLoopPtr& loop, Fn&& fn)
    -> decltype(fn())
{
    using Ret = decltype(fn());
    if (!loop || !loop->isRunning() || loop->isInLoopThread()) {
        return fn();
    }
    auto done = std::make_shared<std::promise<Ret>>();
    auto fut  = done->get_future();
    loop->queueInLoop([done, f = std::forward<Fn>(fn)]() mutable {
        if constexpr (std::is_void_v<Ret>) {
            f();
            done->set_value();
        } else {
            done->set_value(f());
        }
    });
    return fut.get();
}

// ============================================================================
// TcpServer — thin wrapper over hv::TcpServerEventLoopTmpl sharing an IO loop
// ============================================================================

class TcpServer
{
public:
    using ChannelPtr = hv::SocketChannelPtr;

    explicit TcpServer(hv::EventLoopPtr loop)
        : _loop(std::move(loop)), _server(_loop)
    {
        silenceLog();
    }

    ~TcpServer() { stop(); }

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    const hv::EventLoopPtr& loop() const noexcept { return _loop; }

    std::function<void(const ChannelPtr&)>                    onConnect;
    std::function<void(const ChannelPtr&, std::string_view)>  onMessage;
    std::function<void(const ChannelPtr&)>                    onClose;

    bool start(const std::string& host, uint16_t port)
    {
        if (_running.load(std::memory_order_acquire) || !_loop) return false;

        _server.onConnection = [this](const ChannelPtr& ch) {
            if (!ch) return;
            if (ch->isConnected()) {
                ve::platform::setCloseOnExec(ch->fd());
                tcp_nodelay(ch->fd(), 1);
                if (onConnect) onConnect(ch);
            } else {
                if (onClose) onClose(ch);
            }
        };
        _server.onMessage = [this](const ChannelPtr& ch, hv::Buffer* buf) {
            if (!ch || !buf || buf->size() == 0) return;
            if (onMessage) {
                onMessage(ch, std::string_view(static_cast<const char*>(buf->data()), buf->size()));
            }
        };

        uint16_t bound = 0;
        bool ok = runSync(_loop, [this, &host, port, &bound]() -> bool {
            int fd = _server.createsocket(static_cast<int>(port), host.c_str());
            if (fd < 0) return false;
            ve::platform::setCloseOnExec(fd);
            bound = socketLocalPort(fd);
            if (_server.startAccept() != 0) {
                _server.closesocket();
                bound = 0;
                return false;
            }
            return true;
        });
        _bound_port.store(ok ? (bound ? bound : port) : 0, std::memory_order_release);
        _running.store(ok, std::memory_order_release);
        return ok;
    }

    void stop()
    {
        if (!_running.exchange(false, std::memory_order_acq_rel)) return;
        _bound_port.store(0, std::memory_order_release);
        runSync(_loop, [this]() {
            _server.closesocket();
            std::vector<ChannelPtr> active;
            _server.foreachChannel([&](const ChannelPtr& ch) {
                if (ch) active.push_back(ch);
            });
            for (auto& ch : active) {
                ch->onwrite = nullptr;
                ch->close(false);
            }
        });
    }

    bool isRunning() const noexcept
    {
        return _running.load(std::memory_order_acquire);
    }

    uint16_t localPort() const noexcept
    {
        return _bound_port.load(std::memory_order_acquire);
    }

    void send(const std::weak_ptr<hv::SocketChannel>& weakCh, std::string data, bool closeAfter = false)
    {
        if (!_loop || !_loop->isRunning()) return;
        _loop->queueInLoop([weakCh, data = std::move(data), closeAfter]() {
            auto ch = weakCh.lock();
            if (!ch || !ch->isConnected()) return;
            if (!data.empty()) {
                ch->write(data.data(), static_cast<int>(data.size()));
            }
            if (closeAfter) {
                ch->close(false);
            }
        });
    }

    void closeChannel(const std::weak_ptr<hv::SocketChannel>& weakCh)
    {
        if (!_loop || !_loop->isRunning()) return;
        _loop->queueInLoop([weakCh]() {
            if (auto ch = weakCh.lock()) {
                if (ch->isOpened()) ch->close(false);
            }
        });
    }

private:
    hv::EventLoopPtr                       _loop;
    hv::TcpServerEventLoopTmpl<hv::SocketChannel> _server;
    std::atomic<bool>                      _running{false};
    std::atomic<uint16_t>                  _bound_port{0};
};

// ============================================================================
// UdpServer — thin wrapper over hv::UdpServerEventLoopTmpl sharing an IO loop
// ============================================================================

class UdpServer
{
public:
    explicit UdpServer(hv::EventLoopPtr loop)
        : _loop(std::move(loop)), _server(_loop)
    {
        silenceLog();
    }

    ~UdpServer() { stop(); }

    UdpServer(const UdpServer&) = delete;
    UdpServer& operator=(const UdpServer&) = delete;

    const hv::EventLoopPtr& loop() const noexcept { return _loop; }

    std::function<void(const sockaddr_u&, std::string_view)> onDatagram;

    bool start(const std::string& host, uint16_t port)
    {
        if (_running.load(std::memory_order_acquire) || !_loop) return false;

        _server.onMessage = [this](const hv::SocketChannelPtr& ch, hv::Buffer* buf) {
            if (!ch || !buf || buf->size() == 0 || !onDatagram) return;
            sockaddr_u peer{};
            if (auto* addr = hio_peeraddr(ch->io())) {
                std::memcpy(&peer, addr, sizeof(sockaddr_u));
            }
            onDatagram(peer, std::string_view(static_cast<const char*>(buf->data()), buf->size()));
        };

        uint16_t bound = 0;
        bool ok = runSync(_loop, [this, &host, port, &bound]() -> bool {
            int fd = _server.createsocket(static_cast<int>(port), host.c_str());
            if (fd < 0) return false;
            ve::platform::setCloseOnExec(fd);
            bound = socketLocalPort(fd);
            if (_server.startRecv() != 0) {
                _server.closesocket();
                bound = 0;
                return false;
            }
            return true;
        });
        _bound_port.store(ok ? (bound ? bound : port) : 0, std::memory_order_release);
        _running.store(ok, std::memory_order_release);
        return ok;
    }

    void stop()
    {
        if (!_running.exchange(false, std::memory_order_acq_rel)) return;
        _bound_port.store(0, std::memory_order_release);
        runSync(_loop, [this]() {
            if (_server.channel && _server.channel->isOpened()) {
                _server.channel->close(false);
            }
        });
    }

    bool isRunning() const noexcept
    {
        return _running.load(std::memory_order_acquire);
    }

    uint16_t localPort() const noexcept
    {
        return _bound_port.load(std::memory_order_acquire);
    }

    void sendTo(sockaddr_u peer, std::string data)
    {
        if (!_loop || !_loop->isRunning() || data.empty() || !_running.load(std::memory_order_acquire)) return;
        std::weak_ptr<hv::SocketChannel> weak_ch = _server.channel;
        _loop->queueInLoop([weak_ch, peer, data = std::move(data)]() mutable {
            if (auto ch = weak_ch.lock(); ch && ch->isOpened()) {
                hio_sendto(ch->io(), data.data(), data.size(), &peer.sa);
            }
        });
    }

private:
    hv::EventLoopPtr                              _loop;
    hv::UdpServerEventLoopTmpl<hv::SocketChannel> _server;
    std::atomic<bool>                             _running{false};
    std::atomic<uint16_t>                         _bound_port{0};
};

// ============================================================================
// TcpClient — synchronous connect + async recv wrapper over hv::TcpClient
// ============================================================================

class TcpClient
{
public:
    TcpClient() { silenceLog(); }
    ~TcpClient() { stop(); }

    TcpClient(const TcpClient&) = delete;
    TcpClient& operator=(const TcpClient&) = delete;

    std::function<void(std::string_view)>             onMessage;
    std::function<void(int err, const std::string&)>  onDisconnect;

    void setConnectTimeoutMs(int ms)
    {
        _connectTimeoutMs = ms > 0 ? ms : 2000;
    }

    bool connect(const std::string& host, uint16_t port, std::string* errorOut = nullptr)
    {
        stop();

        _stopping.store(false, std::memory_order_release);
        auto thread = std::make_shared<hv::EventLoopThread>();
        thread->start(true);
        auto loop = thread->loop();
        auto client = std::make_shared<hv::TcpClientEventLoopTmpl<hv::SocketChannel>>(loop);
        client->setConnectTimeout(_connectTimeoutMs);

        auto connectPromise = std::make_shared<std::promise<int>>();
        auto connectFuture  = connectPromise->get_future();
        auto settled        = std::make_shared<std::atomic<bool>>(false);

        client->onConnection = [this, connectPromise, settled](const hv::SocketChannelPtr& ch) {
            if (!ch) return;
            if (ch->isConnected()) {
                tcp_nodelay(ch->fd(), 1);
                _connected.store(true, std::memory_order_release);
                if (!settled->exchange(true, std::memory_order_acq_rel)) {
                    connectPromise->set_value(0);
                }
            } else {
                const int err = ch->error();
                _connected.store(false, std::memory_order_release);
                if (!settled->exchange(true, std::memory_order_acq_rel)) {
                    connectPromise->set_value(err != 0 ? err : -1);
                } else if (!_stopping.load(std::memory_order_acquire) && onDisconnect) {
                    std::string msg = err != 0 ? std::string(socket_strerror(err)) : std::string();
                    onDisconnect(err, msg);
                }
            }
        };
        client->onMessage = [this](const hv::SocketChannelPtr&, hv::Buffer* buf) {
            if (!buf || buf->size() == 0 || !onMessage) return;
            onMessage(std::string_view(static_cast<const char*>(buf->data()), buf->size()));
        };

        int initErr = runSync(loop, [client, &host, port]() -> int {
            int fd = client->createsocket(static_cast<int>(port), host.c_str());
            if (fd < 0) return fd;
            ve::platform::setCloseOnExec(fd);
            int ret = client->startConnect();
            return ret;
        });

        if (initErr != 0) {
            if (errorOut) {
                *errorOut = initErr < 0 ? std::string(socket_strerror(-initErr)) : std::string("connect failed");
            }
            thread->stop(true);
            return false;
        }

        int rc = connectFuture.get();
        if (rc != 0) {
            if (errorOut) {
                *errorOut = rc > 0 ? std::string(socket_strerror(rc)) : std::string("connect failed");
            }
            runSync(loop, [client]() {
                if (client->channel && client->channel->isOpened()) client->channel->close(false);
            });
            thread->stop(true);
            return false;
        }

        {
            std::lock_guard<std::mutex> lk(_mtx);
            _thread = std::move(thread);
            _client = std::move(client);
        }
        return isConnected();
    }

    void stop()
    {
        std::shared_ptr<hv::TcpClientEventLoopTmpl<hv::SocketChannel>> client;
        std::shared_ptr<hv::EventLoopThread> thread;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            _stopping.store(true, std::memory_order_release);
            _connected.store(false, std::memory_order_release);
            thread = _thread;
            client = _client;
            // Like EventLoop::stop, leave a self-stopped worker for the owner
            // to join on the next disconnect, reconnect or destruction.
            if (thread && !thread->loop()->isInLoopThread()) {
                _thread.reset();
                _client.reset();
            }
        }
        if (thread && client) {
            auto loop = thread->loop();
            if (loop && loop->isRunning()) {
                runSync(loop, [client]() {
                    if (client->channel && client->channel->isOpened()) {
                        client->channel->close(false);
                    }
                });
            }
            thread->stop(true);
        }
    }

    bool isConnected() const noexcept
    {
        return _connected.load(std::memory_order_acquire);
    }

    void closeChannel()
    {
        std::shared_ptr<hv::TcpClientEventLoopTmpl<hv::SocketChannel>> client;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            client = _client;
        }
        if (client && client->channel) client->channel->close(false);
    }

    bool isLoopThread()
    {
        std::lock_guard<std::mutex> lk(_mtx);
        return _thread && _thread->loop() && _thread->loop()->isInLoopThread();
    }

    bool send(std::string data)
    {
        std::shared_ptr<hv::EventLoopThread> thread;
        std::shared_ptr<hv::TcpClientEventLoopTmpl<hv::SocketChannel>> client;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            thread = _thread;
            client = _client;
        }
        if (!thread || !client || !_connected.load(std::memory_order_acquire)) return false;
        auto loop = thread->loop();
        if (!loop || !loop->isRunning()) return false;
        loop->queueInLoop([client, data = std::move(data)]() {
            if (client->channel && client->channel->isConnected()) {
                client->channel->write(data.data(), static_cast<int>(data.size()));
            }
        });
        return true;
    }

    hv::TimerID setTimeout(int timeoutMs, std::function<void()> cb)
    {
        std::shared_ptr<hv::EventLoopThread> thread;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            thread = _thread;
        }
        if (!thread || !_connected.load(std::memory_order_acquire)) return INVALID_TIMER_ID;
        auto loop = thread->loop();
        if (!loop || !loop->isRunning()) return INVALID_TIMER_ID;
        const int ms = timeoutMs > 0 ? timeoutMs : 1;
        return loop->setTimeout(ms, [fn = std::move(cb)](hv::TimerID) {
            if (fn) fn();
        });
    }

    void cancelTimer(hv::TimerID id)
    {
        if (id == INVALID_TIMER_ID) return;
        std::shared_ptr<hv::EventLoopThread> thread;
        {
            std::lock_guard<std::mutex> lk(_mtx);
            thread = _thread;
        }
        if (!thread) return;
        auto loop = thread->loop();
        if (!loop || !loop->isRunning()) return;
        loop->killTimer(id);
    }

private:
    std::mutex _mtx;
    std::shared_ptr<hv::EventLoopThread> _thread;
    std::shared_ptr<hv::TcpClientEventLoopTmpl<hv::SocketChannel>> _client;
    std::atomic<bool> _connected{false};
    std::atomic<bool> _stopping{false};
    int _connectTimeoutMs = 2000;
};

} // namespace ve::transport
