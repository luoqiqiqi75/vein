#include "ve/qt/data.h"

namespace ve {

DataQObject::DataQObject(Data* data, QObject* parent)
    : QObject(parent)
    , _bridge(std::make_unique<DataSignalBridge>(
          this,
          [this](const QVariant& nv, const QVariant& ov) { emit dataValueChanged(nv, ov); },
          [this](const QString& key, int overlap) { emit dataChildAdded(key, overlap); },
          [this](const QString& key, int overlap) { emit dataChildRemoved(key, overlap); },
          [this]() { emit dataChildReordered(); },
          [this](Object::SignalT sig, const QString& source_path) {
              emit dataActivated(static_cast<qint64>(sig), source_path);
          }))
{
    _bridge->attach(data);
}

DataQObject::~DataQObject() = default;

Data* DataQObject::watchedData() const
{
    return _bridge->data();
}

} // namespace ve
