#include "ve/service/bin_service.h"
#include "ve/core/loop.h"
#include "ve/core/log.h"
#include "src/transport/runtime.h"

namespace ve {
namespace service {

struct BinTcpClient::Private
{
    struct Pending
    {
        Callback    cb;
        Loop*       cb_loop  = nullptr;
        hv::TimerID timer_id = INVALID_TIMER_ID;
    };

    transport::TcpClient client;

    Bytes recv_buf;

    std::mutex pending_mtx;
    std::unordered_map<int64_t, Pending> pending;

    std::mutex notify_mtx;
    Callback   notify_cb;
    Loop*      notify_loop = nullptr;

    std::atomic<int64_t> next_id{1};
    std::atomic<bool>    connected{false};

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
            dispatch(std::move(kv.second.cb), kv.second.cb_loop, Var{});
        }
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
        dispatch(std::move(entry.cb), entry.cb_loop, Var{});
    }

    void onRecv(std::string_view data)
    {
        recv_buf.insert(recv_buf.end(),
                       reinterpret_cast<const uint8_t*>(data.data()),
                       reinterpret_cast<const uint8_t*>(data.data()) + data.size());

        Var msg;
        uint8_t flag = 0;
        while (bin::tryPopFrame(recv_buf, flag, msg)) {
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
                dispatch(std::move(entry.cb), entry.cb_loop, std::move(msg));
            }
        }
    }

    void onDisconnect()
    {
        connected.store(false, std::memory_order_release);
        failAllPending();
    }
};

BinTcpClient::BinTcpClient()
    : _p(std::make_unique<Private>())
{}

BinTcpClient::~BinTcpClient()
{
    disconnect();
}

bool BinTcpClient::connect(const std::string& host, uint16_t port)
{
    disconnect();

    _p->recv_buf.clear();
    _p->client.onMessage    = [this](std::string_view data) { _p->onRecv(data); };
    _p->client.onDisconnect = [this](int, const std::string&) { _p->onDisconnect(); };

    bool ok = _p->client.connect(host, port);
    _p->connected.store(ok, std::memory_order_release);
    return ok;
}

void BinTcpClient::disconnect()
{
    _p->client.stop();
    _p->connected.store(false, std::memory_order_release);
    _p->recv_buf.clear();
    _p->failAllPending();
}

bool BinTcpClient::isConnected() const
{
    return _p->connected.load(std::memory_order_acquire) && _p->client.isConnected();
}

void BinTcpClient::onNotify(Callback cb, Loop* loop)
{
    std::lock_guard<std::mutex> lk(_p->notify_mtx);
    _p->notify_cb = std::move(cb);
    _p->notify_loop = loop;
}

bool BinTcpClient::callAsync(Var request, Callback cb, int timeoutMs, Loop* loop)
{
    if (!isConnected() || !request.isDict()) {
        return false;
    }

    Var req = std::move(request);
    auto& dict = req.toDict();
    int64_t id = 0;
    if (dict.has("id")) {
        id = dict["id"].toInt64();
    } else {
        id = _p->next_id.fetch_add(1, std::memory_order_relaxed);
        dict["id"] = Var(id);
    }

    Bytes frame = bin::encodeFrame(bin::FLAG_REQUEST, req);
    std::string packet(reinterpret_cast<const char*>(frame.data()), frame.size());

    {
        std::lock_guard<std::mutex> lk(_p->pending_mtx);
        if (_p->pending.count(id) > 0) {
            return false; // duplicate in-flight id
        }
        _p->pending.emplace(id, Private::Pending{std::move(cb), loop, INVALID_TIMER_ID});
    }

    hv::TimerID tid = INVALID_TIMER_ID;
    if (timeoutMs > 0) {
        tid = _p->client.setTimeout(timeoutMs, [this, id]() { _p->onTimeout(id); });
        bool still_pending = false;
        {
            std::lock_guard<std::mutex> lk(_p->pending_mtx);
            if (auto it = _p->pending.find(id); it != _p->pending.end()) {
                it->second.timer_id = tid;
                still_pending = true;
            }
        }
        if (!still_pending) {
            _p->client.cancelTimer(tid);
        }
    }

    if (!_p->client.send(std::move(packet))) {
        hv::TimerID cancel_id = INVALID_TIMER_ID;
        {
            std::lock_guard<std::mutex> lk(_p->pending_mtx);
            if (auto it = _p->pending.find(id); it != _p->pending.end()) {
                cancel_id = it->second.timer_id;
                _p->pending.erase(it);
            }
        }
        _p->client.cancelTimer(cancel_id);
        return false;
    }
    return true;
}

bool BinTcpClient::call(Var request, Var& outResponse, int timeoutMs)
{
    if (_p->client.isLoopThread()) {
        veLogW << "BinTcpClient::call would block its own reply on the I/O thread. "
                  "Use callAsync or dispatch the callback to a separate loop.";
        return false;
    }

    struct SyncWaiter
    {
        std::mutex              mtx;
        std::condition_variable cv;
        bool                    done = false;
        Var                     resp;
    };

    auto waiter = std::make_shared<SyncWaiter>();
    const int eff_timeout = timeoutMs > 0 ? timeoutMs : 1;
    bool sent = callAsync(std::move(request), [waiter](const Var& resp) {
        {
            std::lock_guard<std::mutex> lk(waiter->mtx);
            waiter->resp = resp;
            waiter->done = true;
        }
        waiter->cv.notify_one();
    }, eff_timeout, nullptr);

    if (!sent) return false;

    std::unique_lock<std::mutex> lk(waiter->mtx);
    waiter->cv.wait(lk, [&] { return waiter->done; });
    if (!waiter->resp.isDict()) {
        return false;
    }
    outResponse = std::move(waiter->resp);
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
