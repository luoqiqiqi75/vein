#include "ve/qt/data.h"
#include "ve/qt/var.h"

#include "ve/core/data.h"
#include "ve/core/object.h"

#include <QMetaObject>
#include <QPointer>

namespace ve {

struct DataSignalBridge::Impl
{
    DataSignalBridge* owner = nullptr;
    QPointer<QObject> target;
    std::unique_ptr<Object> observer;
    Data* d = nullptr;

    explicit Impl(DataSignalBridge* o, QObject* t)
        : owner(o), target(t) {}

    void attach(Data* data)
    {
        // Killing observer invalidates its Token without dereferencing a possibly destroyed Data*.
        observer.reset();
        d = data;
        if (!d || !target) {
            return;
        }

        observer = std::make_unique<Object>("data_signal_bridge");

        if (auto cb = owner->on_changed) {
            d->connect<Data::DATA_CHANGED>(observer.get(), [tp = target, cb = std::move(cb)](const Var& nv, const Var& ov) {
                if (!tp) return;
                const QVariant qn = qt::varToQVariant(nv);
                const QVariant qo = qt::varToQVariant(ov);
                QMetaObject::invokeMethod(tp.data(), [tp, cb, qn, qo]() {
                    if (tp) cb(qn, qo);
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->on_added) {
            d->connect<Data::DATA_ADDED>(observer.get(), [tp = target, cb = std::move(cb)](const std::string& key, int overlap) {
                if (!tp) return;
                const QString qk = qt::utf8ToQString(key);
                QMetaObject::invokeMethod(tp.data(), [tp, cb, qk, overlap]() {
                    if (tp) cb(qk, overlap);
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->on_removed) {
            d->connect<Data::DATA_REMOVED>(observer.get(), [tp = target, cb = std::move(cb)](const std::string& key, int overlap) {
                if (!tp) return;
                const QString qk = qt::utf8ToQString(key);
                QMetaObject::invokeMethod(tp.data(), [tp, cb, qk, overlap]() {
                    if (tp) cb(qk, overlap);
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->on_reordered) {
            d->connect<Data::DATA_REORDERED>(observer.get(), [tp = target, cb = std::move(cb)]() {
                if (!tp) return;
                QMetaObject::invokeMethod(tp.data(), [tp, cb]() {
                    if (tp) cb();
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->on_activated) {
            d->connect<Data::DATA_ACTIVATED>(observer.get(), [tp = target, root = d, cb = std::move(cb)](Object::SignalT sig, Data* source) {
                if (!tp) return;
                const QString rel = source ? qt::utf8ToQString(source->path(root)) : QString();
                QMetaObject::invokeMethod(tp.data(), [tp, cb, sig, rel]() {
                    if (tp) cb(sig, rel);
                }, Qt::QueuedConnection);
            });
        }
    }
};

DataSignalBridge::DataSignalBridge(QObject* target,
                                   ChangedFn changed_fn,
                                   ChildFn added_fn,
                                   ChildFn removed_fn,
                                   ReorderedFn reordered_fn,
                                   ActivatedFn activated_fn)
    : on_changed(std::move(changed_fn))
    , on_added(std::move(added_fn))
    , on_removed(std::move(removed_fn))
    , on_reordered(std::move(reordered_fn))
    , on_activated(std::move(activated_fn))
    , _impl(std::make_unique<Impl>(this, target))
{
}

DataSignalBridge::~DataSignalBridge() = default;

void DataSignalBridge::attach(Data* data)
{
    _impl->attach(data);
}

void DataSignalBridge::detach()
{
    _impl->attach(nullptr);
}

Data* DataSignalBridge::data() const
{
    return _impl->d;
}

} // namespace ve
