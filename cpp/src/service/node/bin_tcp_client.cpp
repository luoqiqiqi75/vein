#include "bin_frame.h"
#include "ve/core/loop.h"
#include "ve/core/log.h"
#include "../../util/transport/runtime.h"
#include <optional>

namespace ve {
namespace service {

struct BinTcpClient::Private
{
    struct Pending
    {
        Callback    cb;
        Loop*       cb_loop  = nullptr;
        hv::TimerID timer_id = INVALID_TIMER_ID;
        std::shared_ptr<std::promise<Var>> sync;
    };

    transport::TcpClient client;
    Data* runtime = nullptr;

    Bytes recv_buf;

    std::mutex pending_mtx;
    std::unordered_map<int64_t, Pending> pending;

    std::mutex notify_mtx;
    Callback   notify_cb;
    Loop*      notify_loop = nullptr;

    std::atomic<int64_t> next_id{1};

    std::optional<int64_t> send(Var request, Pending entry, int timeoutMs);

    static void dispatch(Callback cb, Loop* cb_loop, Var payload)
    {
        if (!cb) return;
        if (cb_loop) {
            cb_loop->post([cb = std::move(cb), payload = std::move(payload)]() {
                cb(payload);
            });
        } else {
            cb(payload);
        }
    }

    void failAllPending()
    {
        std::unordered_map<int64_t, Pending> drained;
        {
            std::lock_guard<std::mutex> lk(pending_mtx);
            drained.swap(pending);
        }
        for (auto& kv : drained) {
            client.cancelTimer(kv.second.timer_id);
            complete(std::move(kv.second), Var{});
        }
    }

    static void complete(Pending entry, Var payload)
    {
        if (entry.sync) entry.sync->set_value(std::move(payload));
        else dispatch(std::move(entry.cb), entry.cb_loop, std::move(payload));
    }

    void onTimeout(int64_t id)
    {
        Pending entry;
        {
            std::lock_guard<std::mutex> lk(pending_mtx);
            auto it = pending.find(id);
            if (it == pending.end()) return;
            entry = std::move(it->second);
            pending.erase(it);
        }
        complete(std::move(entry), Var{});
    }

    void onRecv(std::string_view data)
    {
        recv_buf.insert(recv_buf.end(),
                       reinterpret_cast<const uint8_t*>(data.data()),
                       reinterpret_cast<const uint8_t*>(data.data()) + data.size());

        Var msg;
        uint8_t flag = 0;
        while (recv_buf.size() >= bin::FRAME_HEADER_SIZE) {
            if (bin::payloadSize(recv_buf.data()) > bin::MAX_PAYLOAD) {
                recv_buf.clear();
                client.closeChannel();
                return;
            }
            if (!bin::tryPopFrame(recv_buf, flag, msg)) break;
            uint8_t ty = static_cast<uint8_t>(flag & bin::FLAG_TYPE_MASK);
            if (ty == bin::FLAG_NOTIFY) {
                Callback cb;
                Loop* cb_loop = nullptr;
                {
                    std::lock_guard<std::mutex> lk(notify_mtx);
                    cb = notify_cb;
                    cb_loop = notify_loop;
                }
                dispatch(std::move(cb), cb_loop, std::move(msg));
                continue;
            }
            if (ty != bin::FLAG_RESPONSE && ty != bin::FLAG_ERROR) {
                continue;
            }
            if (!msg.isDict()) {
                continue;
            }
            auto& dict = msg.toDict();
            if (!dict.has("id")) {
                continue;
            }
            const int64_t rid = dict["id"].toInt64();
            Pending entry;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(pending_mtx);
                auto it = pending.find(rid);
                if (it != pending.end()) {
                    entry = std::move(it->second);
                    pending.erase(it);
                    found = true;
                }
            }
            if (found) {
                client.cancelTimer(entry.timer_id);
                complete(std::move(entry), std::move(msg));
            }
        }
    }

    void onDisconnect(const std::string& error)
    {
        if (runtime) {
            runtime->set("connected", false);
            runtime->set("last_error", error);
        }
        failAllPending();
    }
};

BinTcpClient::BinTcpClient()
    : _p(std::make_unique<Private>())
{}

BinTcpClient::BinTcpClient(Data* endpoint) : BinTcpClient()
{
    _p->runtime = endpoint->at("runtime");
    _p->client.setConnectTimeoutMs(endpoint->get("config/connect_timeout_ms").toInt(2000));
}

BinTcpClient::~BinTcpClient()
{
    disconnect();
}

bool BinTcpClient::connect(const std::string& host, uint16_t port)
{
    disconnect();

    _p->recv_buf.clear();
    _p->client.onMessage    = [this](std::string_view data) { _p->onRecv(data); };
    _p->client.onDisconnect = [this](int, const std::string& error) { _p->onDisconnect(error); };

    std::string error;
    const bool connected = _p->client.connect(host, port, &error);
    if (auto* runtime = _p->runtime) {
        runtime->set("host", host);
        runtime->set("port", static_cast<int>(port));
        runtime->set("last_error", error);
        runtime->set("connected", connected);
        if (!isConnected()) runtime->update("connected", false);
    }
    return connected;
}

void BinTcpClient::disconnect()
{
    _p->client.stop();
    if (_p->runtime) _p->runtime->update("connected", false);
    _p->recv_buf.clear();
    _p->failAllPending();
}

bool BinTcpClient::isConnected() const
{
    return _p->client.isConnected();
}

void BinTcpClient::onNotify(Callback cb, Loop* loop)
{
    std::lock_guard<std::mutex> lk(_p->notify_mtx);
    _p->notify_cb = std::move(cb);
    _p->notify_loop = loop;
}

std::optional<int64_t> BinTcpClient::Private::send(Var req, Pending entry, int timeoutMs)
{
    if (!client.isConnected() || !req.isDict()) return std::nullopt;

    auto& dict = req.toDict();
    int64_t id = 0;
    if (dict.has("id")) {
        id = dict["id"].toInt64();
    } else {
        id = next_id.fetch_add(1, std::memory_order_relaxed);
        dict["id"] = Var(id);
    }

    Bytes frame = bin::encodeFrame(bin::FLAG_REQUEST, req);
    std::string packet(reinterpret_cast<const char*>(frame.data()), frame.size());

    // Reply, timeout and disconnect all acquire this mutex to claim completion.
    // Publish the entry only for a request accepted by the transport.
    std::lock_guard<std::mutex> lk(pending_mtx);
    if (pending.count(id) || !client.send(std::move(packet))) return std::nullopt;
    if (timeoutMs > 0) {
        entry.timer_id = client.setTimeout(timeoutMs, [this, id]() { onTimeout(id); });
    }
    pending.emplace(id, std::move(entry));
    return id;
}

bool BinTcpClient::callAsync(Var request, Callback cb, int timeoutMs, Loop* loop)
{
    return _p->send(std::move(request), {std::move(cb), loop}, timeoutMs).has_value();
}

bool BinTcpClient::call(Var request, Var& outResponse, int timeoutMs)
{
    if (_p->client.isLoopThread()) {
        veLogW << "BinTcpClient::call would block its own reply on the I/O thread. "
                  "Use callAsync or dispatch the callback to a separate loop.";
        return false;
    }

    // The caller owns the deadline even when the I/O thread is busy in a callback.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 1);
    auto waiter = std::make_shared<std::promise<Var>>();
    auto response = waiter->get_future();
    Private::Pending entry;
    entry.sync = waiter;
    auto id = _p->send(std::move(request), std::move(entry), 0);
    if (!id) return false;
    if (response.wait_until(deadline) != std::future_status::ready) {
        std::lock_guard<std::mutex> lk(_p->pending_mtx);
        auto it = _p->pending.find(*id);
        if (it != _p->pending.end() && it->second.sync == waiter) _p->pending.erase(it);
        return false;
    }
    Var reply = response.get();
    if (!reply.isDict()) return false;
    outResponse = std::move(reply);
    return true;
}

Result BinTcpClient::unpackReply(const Var& response, Var* outData)
{
    if (!response.isDict()) {
        return Result::fail("no response");
    }
    const auto& dict = response.toDict();
    const int code = dict.has("code") ? dict.value("code").toInt(Result::FAILED) : Result::FAILED;
    const std::string msg = dict.has("message") ? dict.value("message").toString() : std::string{};
    if (outData) {
        *outData = dict.has("data") ? dict.value("data") : Var{};
    }
    return Result(code, msg);
}

} // namespace service
} // namespace ve
