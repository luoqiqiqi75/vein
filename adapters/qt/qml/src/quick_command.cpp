// ----------------------------------------------------------------------------
// quick_command.cpp — QML singleton bridge for ve::Command (VECmd)
// ----------------------------------------------------------------------------

#include "ve/qt/qml/command.h"
#include "ve/qt/qml/data.h"

#include "ve/core/command.h"
#include "ve/qt/schema.h"
#include "ve/qt/var.h"

#include <QCoreApplication>
#include <QJSEngine>
#include <QMetaObject>
#include <QMetaType>
#include <QPointer>
#include <QThread>

namespace ve {

namespace {

bool isJsValueVariant(const QVariant& var)
{
    if (!var.isValid()) {
        return false;
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return var.typeId() == QMetaType::fromType<QJSValue>().id();
#else
    return var.userType() == qMetaTypeId<QJSValue>();
#endif
}

bool hasPayload(const QVariant& v)
{
    if (!v.isValid()) {
        return false;
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return v.typeId() != QMetaType::Nullptr;
#else
    return v.userType() != QMetaType::Nullptr;
#endif
}

QVariantMap notFoundResult(const QString& key)
{
    return {
        {QStringLiteral("ok"), false},
        {QStringLiteral("code"), -3},
        {QStringLiteral("message"), QStringLiteral("command not found: ") + key},
    };
}

QVariantMap commandResultMap(const Command& cmd)
{
    const Result res = cmd.result();
    return {
        {QStringLiteral("ok"), res.isSuccess()},
        {QStringLiteral("code"), res.code()},
        {QStringLiteral("message"), qt::utf8ToQString(res.message())},
        {QStringLiteral("data"), schema::fromData<schema::QVariantS>(cmd.outputData())},
    };
}

// Keeps QJSValue strictly owned and destroyed on the QML thread.
struct JsCallbackHolder : QObject
{
    QPointer<QJSEngine> engine;
    QJSValue callback;

    JsCallbackHolder(QJSEngine* eng, QJSValue cb, QObject* parent)
        : QObject(parent), engine(eng), callback(std::move(cb))
    {}
};

void dispatchJsResult(const QPointer<QObject>& dispatch_target,
                      const QPointer<JsCallbackHolder>& holder,
                      QVariantMap result_map)
{
    if (!dispatch_target || !holder) {
        return;
    }
    QMetaObject::invokeMethod(
        dispatch_target.data(),
        [holder, result_map = std::move(result_map)]() {
            if (!holder) {
                return;
            }
            QJSValue cb = holder->callback;
            QJSEngine* eng = holder->engine.data();
            delete holder.data();
            if (eng && cb.isCallable()) {
                cb.call({eng->toScriptValue(result_map)});
            }
        },
        Qt::QueuedConnection);
}

} // namespace

QuickCommand::QuickCommand(QObject* parent) : QObject(parent) {}

QuickCommand::~QuickCommand() = default;

bool QuickCommand::has(const QString& key) const
{
    return command::factory().has(qt::qStringToUtf8(key));
}

QStringList QuickCommand::keys(const QString& prefix) const
{
    QStringList out;
    const Strings all = command::factory().keys();
    out.reserve(all.sizeAsInt());
    for (const std::string& k : all) {
        const QString qk = qt::utf8ToQString(k);
        if (prefix.isEmpty() || qk.startsWith(prefix)) {
            out.append(qk);
        }
    }
    return out;
}

QVariantMap QuickCommand::describe(const QString& key) const
{
    const std::string utf8 = qt::qStringToUtf8(key);
    auto& fac = command::factory();
    if (!fac.has(utf8)) {
        return {};
    }
    Data instr;
    if (!command::instruction(fac, utf8, &instr)) {
        return {};
    }
    return schema::fromData<schema::QVariantS>(&instr).toMap();
}

QVariantMap QuickCommand::run(const QString& key, const QVariant& params) const
{
    Command cmd = command::create(qt::qStringToUtf8(key));
    if (!cmd.valid()) {
        return notFoundResult(key);
    }
    const QVariant unwrapped = qt::unwrapJsValue(params);
    if (hasPayload(unwrapped)) {
        schema::toData<schema::QVariantS>(cmd.inputData(), unwrapped);
    }
    cmd.run();
    return commandResultMap(cmd);
}

void QuickCommand::call(const QString& key, const QVariant& params, const QJSValue& callback) const
{
    QVariant effective_params = params;
    QJSValue effective_callback = callback;
    if (!effective_callback.isCallable() && isJsValueVariant(params)) {
        const QJSValue maybe_cb = params.value<QJSValue>();
        if (maybe_cb.isCallable()) {
            effective_callback = maybe_cb;
            effective_params = QVariant();
        }
    }

    QPointer<JsCallbackHolder> holder;
    QCoreApplication* app = QCoreApplication::instance();
    const QPointer<QObject> dispatch_target = (app && thread() == app->thread())
        ? static_cast<QObject*>(app)
        : static_cast<QObject*>(const_cast<QuickCommand*>(this));

    if (effective_callback.isCallable()) {
        QJSEngine* eng = qjsEngine(this);
        if (!eng) {
            eng = qobject_cast<QJSEngine*>(parent());
        }
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
        if (!eng) {
            eng = effective_callback.engine();
        }
#endif
        if (eng) {
            holder = new JsCallbackHolder(eng, effective_callback, const_cast<QuickCommand*>(this));
        }
    }

    Command cmd = command::create(qt::qStringToUtf8(key));
    if (!cmd.valid()) {
        if (holder) {
            dispatchJsResult(dispatch_target, holder, notFoundResult(key));
        }
        return;
    }

    const QVariant unwrapped = qt::unwrapJsValue(effective_params);
    if (hasPayload(unwrapped)) {
        schema::toData<schema::QVariantS>(cmd.inputData(), unwrapped);
    }

    if (!holder) {
        cmd.call({});
        return;
    }

    cmd.call([dispatch_target, holder](Command& finished) {
        dispatchJsResult(dispatch_target, holder, commandResultMap(finished));
    });
}

} // namespace ve
