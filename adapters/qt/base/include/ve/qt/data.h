// ----------------------------------------------------------------------------
// data.h — DataSignalBridge and DataQObject (ve::Data -> Qt signal forwarding)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/object.h"
#include "ve/qt/global.h"

#include <QObject>
#include <QString>
#include <QVariant>

namespace ve {

class Data;

class VE_QT_API DataSignalBridge
{
public:
    using ChangedFn   = std::function<void(const QVariant& new_val, const QVariant& old_val)>;
    using ChildFn     = std::function<void(const QString& key, int overlap)>;
    using ReorderedFn = std::function<void()>;
    using ActivatedFn = std::function<void(Object::SignalT signal, const QString& source_path)>;

    explicit DataSignalBridge(QObject* target,
                              ChangedFn on_changed = {},
                              ChildFn on_added = {},
                              ChildFn on_removed = {},
                              ReorderedFn on_reordered = {},
                              ActivatedFn on_activated = {});
    ~DataSignalBridge();

    void attach(Data* data);
    void detach();

    Data* data() const;

    ChangedFn   on_changed;
    ChildFn     on_added;
    ChildFn     on_removed;
    ReorderedFn on_reordered;
    ActivatedFn on_activated;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

class VE_QT_API DataQObject : public QObject
{
    Q_OBJECT

public:
    explicit DataQObject(Data* data, QObject* parent = nullptr);
    ~DataQObject() override;

    Data* watchedData() const;

signals:
    void dataValueChanged(const QVariant& newValue, const QVariant& oldValue);
    void dataChildAdded(const QString& key, int overlap);
    void dataChildRemoved(const QString& key, int overlap);
    void dataChildReordered();
    void dataActivated(qint64 signal, const QString& sourcePath);

private:
    std::unique_ptr<DataSignalBridge> _bridge;
};

} // namespace ve
