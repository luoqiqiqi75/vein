// ----------------------------------------------------------------------------
// command.h — QML singleton bridge for ve::Command (VECmd)
// ----------------------------------------------------------------------------
#pragma once

#include "ve/qt/qml/global.h"

#include <QJSValue>
#include <QObject>
#include <QStringList>
#include <QVariant>

namespace ve {

class VE_QML_API QuickCommand : public QObject
{
    Q_OBJECT

public:
    explicit QuickCommand(QObject* parent = nullptr);
    ~QuickCommand() override;

public slots:
    bool has(const QString& key) const;
    QStringList keys(const QString& prefix = {}) const;
    QVariantMap describe(const QString& key) const;

    QVariantMap run(const QString& key, const QVariant& params = {}) const;
    void call(const QString& key, const QVariant& params = {}, const QJSValue& callback = {}) const;
};

} // namespace ve
