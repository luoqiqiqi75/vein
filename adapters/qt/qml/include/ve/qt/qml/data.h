// ----------------------------------------------------------------------------
// data.h — unified QML bridge for ve::Data (VEData / VENode)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/qt/qml/global.h"

#include <QObject>
#include <QStringList>
#include <QVariant>

namespace ve {

class Data;

namespace qt {

VE_QML_API QVariant unwrapJsValue(const QVariant& var);

} // namespace qt

class VE_QML_API QuickData : public QObject
{
    Q_OBJECT

    Q_PROPERTY(bool valid READ valid NOTIFY pathChanged)
    Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
    Q_PROPERTY(QVariant value READ value WRITE setValue NOTIFY changed)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool watch READ watch WRITE setWatch NOTIFY watchChanged)

public:
    explicit QuickData(QObject* parent = nullptr);
    explicit QuickData(Data* data, QObject* parent = nullptr);
    explicit QuickData(const QString& path, QObject* parent = nullptr);
    ~QuickData() override;

    Data* veData() const;

    bool valid() const;

    QString path() const;
    void setPath(const QString& path);

    QVariant value() const;
    void setValue(const QVariant& value);

    int count() const;

    bool watch() const;
    void setWatch(bool on);

signals:
    void pathChanged(const QString& path);
    void changed(const QVariant& value);
    void added(const QString& key);
    void removed(const QString& key);
    void reordered();
    void countChanged(int count);
    void watchChanged(bool watching);
    void activated(qint64 signal, const QString& sourcePath);

public slots:
    QVariant get(const QString& sub_path = {}, const QVariant& default_val = {}) const;
    void set(const QString& sub_path, const QVariant& val);

    QVariant toVar(const QString& sub_path = {}) const;
    void fromVar(const QVariant& var);
    void fromVar(const QString& sub_path, const QVariant& var);

    QStringList keys(int offset = 0, int limit = -1) const;
    bool has(const QString& sub_path) const;
    bool erase(const QString& sub_path);
    void watchAll(bool on, int depth = -1);

    void trigger(const QString& sub_path = {}) const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace ve
