// ----------------------------------------------------------------------------
// test_qt_data_bridge.cpp — DataSignalBridge / DataQObject signals (Qt Core)
// ----------------------------------------------------------------------------

#include "qt_test.h"

#include "ve/core/data.h"
#include "ve/qt/data.h"

#include <QObject>

using namespace ve;

VE_TEST(qt_data_qobject_forwards_signals_and_single_reordered) {
    Data list("list");
    list.append("a")->set(1);
    list.append("b")->set(2);
    list.append("c")->set(3);

    DataQObject qobj(&list);
    VE_ASSERT_EQ(qobj.watchedData(), &list);

    int qobj_changed = 0, qobj_added = 0, qobj_removed = 0, qobj_reordered = 0;
    QVariant last_val;
    QObject::connect(&qobj, &DataQObject::dataValueChanged, &qobj, [&](const QVariant& nv, const QVariant&) {
        ++qobj_changed;
        last_val = nv;
    });
    QObject::connect(&qobj, &DataQObject::dataChildAdded, &qobj, [&](const QString&, int) { ++qobj_added; });
    QObject::connect(&qobj, &DataQObject::dataChildRemoved, &qobj, [&](const QString&, int) { ++qobj_removed; });
    QObject::connect(&qobj, &DataQObject::dataChildReordered, &qobj, [&]() { ++qobj_reordered; });

    VE_ASSERT(list.reorder(0, 2));
    VE_ASSERT(VE_QT_WAIT([&] { return qobj_reordered == 1; }));
    VE_QT_SETTLE(20);

    VE_ASSERT_EQ(qobj_added, 0);
    VE_ASSERT_EQ(qobj_removed, 0);
    VE_ASSERT_EQ(qobj_reordered, 1);

    // No-op reorder emits nothing
    VE_ASSERT(!list.reorder(1, 1));
    VE_QT_SETTLE(20);
    VE_ASSERT_EQ(qobj_reordered, 1);

    list.set(42);
    VE_ASSERT(VE_QT_WAIT([&] { return qobj_changed == 1; }));
    VE_ASSERT_EQ(last_val.toInt(), 42);
}

VE_TEST(qt_data_qobject_forwards_data_activated_with_relative_paths) {
    Data root("root");
    root.set("a", 1);
    root.set("a/sub", 2);
    root.watchAll(true);

    DataQObject qobj(&root);

    std::vector<std::pair<qint64, QString>> events;
    QObject::connect(&qobj, &DataQObject::dataActivated, &qobj, [&](qint64 sig, const QString& source_path) {
        events.emplace_back(sig, source_path);
    });

    root.find("a")->set(10);
    VE_ASSERT(VE_QT_WAIT([&] { return events.size() == 1; }));
    VE_ASSERT_EQ(events[0].first, static_cast<qint64>(Data::DATA_CHANGED));
    VE_ASSERT(events[0].second == QStringLiteral("a"));

    root.find("a/sub")->set(20);
    VE_ASSERT(VE_QT_WAIT([&] { return events.size() == 2; }));
    VE_ASSERT_EQ(events[1].first, static_cast<qint64>(Data::DATA_CHANGED));
    VE_ASSERT(events[1].second == QStringLiteral("a/sub"));

    root.set(99);
    VE_ASSERT(VE_QT_WAIT([&] { return events.size() == 3; }));
    VE_ASSERT_EQ(events[2].first, static_cast<qint64>(Data::DATA_CHANGED));
    VE_ASSERT(events[2].second.isEmpty());

    root.append("b");
    VE_ASSERT(VE_QT_WAIT([&] { return events.size() == 4; }));
    VE_ASSERT_EQ(events[3].first, static_cast<qint64>(Data::DATA_ADDED));
    VE_ASSERT(events[3].second.isEmpty());
}
