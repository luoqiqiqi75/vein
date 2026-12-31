// ----------------------------------------------------------------------------
// quick_data.cpp — unified QML bridge for ve::Data (VEData / VENode)
// ----------------------------------------------------------------------------

#include "ve/qt/qml/data.h"

#include "ve/core/data.h"
#include "ve/qt/data.h"
#include "ve/qt/schema.h"
#include "ve/qt/var.h"

#include <QJSValue>
#include <QMetaType>

namespace ve {

namespace qt {

QVariant unwrapJsValue(const QVariant& var)
{
    if (!var.isValid()) {
        return var;
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const int js_tid = QMetaType::fromType<QJSValue>().id();
    const int tid = var.typeId();
#else
    const int js_tid = qMetaTypeId<QJSValue>();
    const int tid = var.userType();
#endif
    if (tid == js_tid) {
        const QVariant converted = var.value<QJSValue>().toVariant();
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        return converted.typeId() == js_tid ? QVariant() : unwrapJsValue(converted);
#else
        return converted.userType() == js_tid ? QVariant() : unwrapJsValue(converted);
#endif
    }
    if (tid == QMetaType::QVariantList) {
        QVariantList list = var.toList();
        for (QVariant& item : list) {
            item = unwrapJsValue(item);
        }
        return list;
    }
    if (tid == QMetaType::QVariantMap) {
        QVariantMap map = var.toMap();
        for (auto it = map.begin(); it != map.end(); ++it) {
            it.value() = unwrapJsValue(it.value());
        }
        return map;
    }
    return var;
}

} // namespace qt

namespace {

bool sameVariant(const QVariant& a, const QVariant& b)
{
    if (!a.isValid() && !b.isValid()) {
        return true;
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    if (a.typeId() != b.typeId()) {
        return false;
    }
#else
    if (a.userType() != b.userType()) {
        return false;
    }
#endif
    return a == b;
}

} // namespace

struct QuickData::Private
{
    QuickData* qobj;
    DataSignalBridge bridge;

    explicit Private(QuickData* q)
        : qobj(q), bridge(q)
    {
        bridge.on_changed = [this](const QVariant& nv, const QVariant&) {
            emit qobj->changed(nv);
        };
        bridge.on_added = [this](const QString& key, int) {
            emit qobj->added(key);
            emit qobj->countChanged(qobj->count());
        };
        bridge.on_removed = [this](const QString& key, int) {
            emit qobj->removed(key);
            emit qobj->countChanged(qobj->count());
        };
        bridge.on_reordered = [this]() {
            emit qobj->reordered();
        };
        bridge.on_activated = [this](Object::SignalT sig, const QString& source_path) {
            emit qobj->activated(static_cast<qint64>(sig), source_path);
        };
    }
};

QuickData::QuickData(QObject* parent)
    : QObject(parent), _p(std::make_unique<Private>(this))
{}

QuickData::QuickData(Data* data, QObject* parent)
    : QuickData(parent)
{
    _p->bridge.attach(data);
}

QuickData::QuickData(const QString& path, QObject* parent)
    : QuickData(parent)
{
    setPath(path);
}

QuickData::~QuickData() = default;

Data* QuickData::veData() const { return _p->bridge.data(); }

bool QuickData::valid() const { return _p->bridge.data() != nullptr; }

QString QuickData::path() const
{
    Data* d = _p->bridge.data();
    return d ? qt::utf8ToQString(d->path()) : QString();
}

void QuickData::setPath(const QString& path)
{
    Data* old_data = _p->bridge.data();
    const QVariant old_val = value();
    const int old_count = count();
    const bool old_watch = watch();

    Data* target = path.isEmpty() ? nullptr : ve::d(qt::qStringToUtf8(path));
    if (target == old_data) {
        return;
    }

    _p->bridge.attach(target);
    emit pathChanged(this->path());

    const QVariant new_val = value();
    if (!sameVariant(old_val, new_val)) {
        emit changed(new_val);
    }
    const int new_count = count();
    if (new_count != old_count) {
        emit countChanged(new_count);
    }
    const bool new_watch = watch();
    if (new_watch != old_watch) {
        emit watchChanged(new_watch);
    }
}

QVariant QuickData::value() const
{
    Data* d = _p->bridge.data();
    return d ? qt::varToQVariant(d->get()) : QVariant();
}

void QuickData::setValue(const QVariant& value)
{
    if (Data* d = _p->bridge.data()) {
        d->set(qt::qVariantToVar(qt::unwrapJsValue(value)));
    }
}

int QuickData::count() const
{
    Data* d = _p->bridge.data();
    return d ? d->count() : 0;
}

bool QuickData::watch() const
{
    Data* d = _p->bridge.data();
    return d ? d->isWatching() : false;
}

void QuickData::setWatch(bool on)
{
    Data* d = _p->bridge.data();
    if (!d || d->isWatching() == on) {
        return;
    }
    d->watch(on);
    emit watchChanged(on);
}

QVariant QuickData::get(const QString& sub_path, const QVariant& default_val) const
{
    Data* d = _p->bridge.data();
    if (!d) {
        return qt::unwrapJsValue(default_val);
    }
    Data* target = sub_path.isEmpty() ? d : d->find(qt::qStringToUtf8(sub_path));
    if (!target) {
        return qt::unwrapJsValue(default_val);
    }
    const Var v = target->get();
    if (v.isNull()) {
        return qt::unwrapJsValue(default_val);
    }
    return qt::varToQVariant(v);
}

void QuickData::set(const QString& sub_path, const QVariant& val)
{
    Data* d = _p->bridge.data();
    if (!d) {
        return;
    }
    Data* target = sub_path.isEmpty() ? d : d->at(qt::qStringToUtf8(sub_path));
    if (target) {
        target->set(qt::qVariantToVar(qt::unwrapJsValue(val)));
    }
}

QVariant QuickData::toVar(const QString& sub_path) const
{
    Data* d = _p->bridge.data();
    if (!d) {
        return {};
    }
    Data* target = sub_path.isEmpty() ? d : d->find(qt::qStringToUtf8(sub_path));
    if (!target) {
        return {};
    }
    return schema::fromData<schema::QVariantS>(target);
}

void QuickData::fromVar(const QVariant& var)
{
    if (Data* d = _p->bridge.data()) {
        schema::toData<schema::QVariantS>(d, qt::unwrapJsValue(var));
    }
}

void QuickData::fromVar(const QString& sub_path, const QVariant& var)
{
    Data* d = _p->bridge.data();
    if (!d) {
        return;
    }
    Data* target = sub_path.isEmpty() ? d : d->at(qt::qStringToUtf8(sub_path));
    if (target) {
        schema::toData<schema::QVariantS>(target, qt::unwrapJsValue(var));
    }
}

QStringList QuickData::keys(int offset, int limit) const
{
    Data* d = _p->bridge.data();
    if (!d) {
        return {};
    }
    const Strings ls_keys = d->ls(offset, limit);
    QStringList out;
    out.reserve(ls_keys.sizeAsInt());
    for (const std::string& k : ls_keys) {
        out.append(qt::utf8ToQString(k));
    }
    return out;
}

bool QuickData::has(const QString& sub_path) const
{
    Data* d = _p->bridge.data();
    if (!d) {
        return false;
    }
    if (sub_path.isEmpty()) {
        return true;
    }
    return d->find(qt::qStringToUtf8(sub_path)) != nullptr;
}

bool QuickData::erase(const QString& sub_path)
{
    Data* d = _p->bridge.data();
    if (!d || sub_path.isEmpty()) {
        return false;
    }
    return d->erase(qt::qStringToUtf8(sub_path));
}

void QuickData::watchAll(bool on, int depth)
{
    Data* d = _p->bridge.data();
    if (!d) {
        return;
    }
    const bool before = d->isWatching();
    d->watchAll(on, depth);
    const bool after = d->isWatching();
    if (after != before) {
        emit watchChanged(after);
    }
}

void QuickData::trigger(const QString& sub_path) const
{
    Data* d = _p->bridge.data();
    if (!d) {
        return;
    }
    Data* target = sub_path.isEmpty() ? d : d->find(qt::qStringToUtf8(sub_path));
    if (target) {
        target->trigger();
    }
}

} // namespace ve
