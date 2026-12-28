#include "ve/qt/data_signal_bridge.h"

#include "ve/core/data.h"
#include "ve/core/object.h"
#include "ve/qt/var_qt.h"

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

        if (auto cb = owner->onChanged) {
            d->connect<Data::DATA_CHANGED>(observer.get(), [tp = target, cb = std::move(cb)](const Var& nv, const Var& ov) {
                if (!tp) return;
                const QVariant qn = qt::varToQVariant(nv);
                const QVariant qo = qt::varToQVariant(ov);
                QMetaObject::invokeMethod(tp.data(), [tp, cb, qn, qo]() {
                    if (tp) cb(qn, qo);
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->onAdded) {
            d->connect<Data::DATA_ADDED>(observer.get(), [tp = target, cb = std::move(cb)](const std::string& key, int overlap) {
                if (!tp) return;
                const QString qk = qt::utf8ToQString(key);
                QMetaObject::invokeMethod(tp.data(), [tp, cb, qk, overlap]() {
                    if (tp) cb(qk, overlap);
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->onRemoved) {
            d->connect<Data::DATA_REMOVED>(observer.get(), [tp = target, cb = std::move(cb)](const std::string& key, int overlap) {
                if (!tp) return;
                const QString qk = qt::utf8ToQString(key);
                QMetaObject::invokeMethod(tp.data(), [tp, cb, qk, overlap]() {
                    if (tp) cb(qk, overlap);
                }, Qt::QueuedConnection);
            });
        }

        if (auto cb = owner->onReordered) {
            d->connect<Data::DATA_REORDERED>(observer.get(), [tp = target, cb = std::move(cb)]() {
                if (!tp) return;
                QMetaObject::invokeMethod(tp.data(), [tp, cb]() {
                    if (tp) cb();
                }, Qt::QueuedConnection);
            });
        }
    }
};

DataSignalBridge::DataSignalBridge(QObject* target,
                                   ChangedFn onChanged_,
                                   ChildFn onAdded_,
                                   ChildFn onRemoved_,
                                   ReorderedFn onReordered_)
    : onChanged(std::move(onChanged_))
    , onAdded(std::move(onAdded_))
    , onRemoved(std::move(onRemoved_))
    , onReordered(std::move(onReordered_))
    , impl_(std::make_unique<Impl>(this, target))
{
}

DataSignalBridge::~DataSignalBridge() = default;

void DataSignalBridge::attach(Data* data)
{
    impl_->attach(data);
}

void DataSignalBridge::detach()
{
    impl_->attach(nullptr);
}

Data* DataSignalBridge::data() const
{
    return impl_->d;
}

} // namespace ve
