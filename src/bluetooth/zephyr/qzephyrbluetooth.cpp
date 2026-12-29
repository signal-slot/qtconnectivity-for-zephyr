// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "qzephyrbluetooth_p.h"

#include <QtCore/qabstracteventdispatcher.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qhash.h>
#include <QtCore/qsysinfo.h>
#include <QtCore/quuid.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <cerrno>
#include <cstring>

QT_BEGIN_NAMESPACE

Q_LOGGING_CATEGORY(QT_BT_ZEPHYR, "qt.bluetooth.zephyr")

namespace QtZephyrBluetooth {

namespace {

struct Posted
{
    Posted *next;
    std::function<void()> fn;
};

struct k_spinlock postedLock;
Posted *postedHead = nullptr;
Posted *postedTail = nullptr;
atomic_t postedPending = ATOMIC_INIT(0);
atomic_ptr_t dispatcherPtr = ATOMIC_PTR_INIT(nullptr); // QAbstractEventDispatcher *
QObject *context = nullptr;
bool enabled = false;

QHash<quint64, uint8_t> &addressTypes()
{
    static QHash<quint64, uint8_t> types;
    return types;
}

void runPosted()
{
    k_spinlock_key_t key = k_spin_lock(&postedLock);
    Posted *p = postedHead;
    postedHead = postedTail = nullptr;
    k_spin_unlock(&postedLock, key);
    while (p) {
        Posted *next = p->next;
        p->fn();
        delete p;
        p = next;
    }
}

// The posted functions run from an event of `context` in the application's
// thread. The dispatcher's awake() comes after each wake up; it is emitted
// inside the dispatcher, so the functions run from a queued call instead.
void connectDispatcher()
{
    if (context)
        return;
    QCoreApplication *app = QCoreApplication::instance();
    QAbstractEventDispatcher *dispatcher =
            QAbstractEventDispatcher::instance(app ? app->thread() : nullptr);
    if (!app || !dispatcher) {
        qCWarning(QT_BT_ZEPHYR) << "No event dispatcher: Bluetooth events are not delivered";
        return;
    }
    context = new QObject(app);
    QObject::connect(dispatcher, &QAbstractEventDispatcher::awake, context, [] {
        if (atomic_cas(&postedPending, 1, 0))
            QMetaObject::invokeMethod(context, &runPosted, Qt::QueuedConnection);
    });
    atomic_ptr_set(&dispatcherPtr, dispatcher);
    // Functions posted before (none are expected) run too.
    if (atomic_get(&postedPending))
        dispatcher->wakeUp();
}

} // namespace

bool enable()
{
    connectDispatcher();
    if (enabled)
        return true;
    const int err = bt_enable(nullptr);
    if (err && err != -EALREADY) {
        qCWarning(QT_BT_ZEPHYR) << "bt_enable() failed:" << err;
        return false;
    }
    enabled = true;
    return true;
}

void postToQt(std::function<void()> &&fn)
{
    auto *p = new Posted{nullptr, std::move(fn)};
    k_spinlock_key_t key = k_spin_lock(&postedLock);
    if (postedTail)
        postedTail->next = p;
    else
        postedHead = p;
    postedTail = p;
    k_spin_unlock(&postedLock, key);
    if (!atomic_set(&postedPending, 1)) {
        if (auto *dispatcher = static_cast<QAbstractEventDispatcher *>(atomic_ptr_get(&dispatcherPtr)))
            dispatcher->wakeUp();
    }
}

QBluetoothAddress fromZephyr(const bt_addr_le_t &address)
{
    quint64 value = 0;
    for (int i = 0; i < 6; ++i)
        value |= quint64(address.a.val[i]) << (8 * i);
    return QBluetoothAddress(value);
}

bt_addr_le_t toZephyr(const QBluetoothAddress &address, uint8_t type)
{
    bt_addr_le_t result{};
    result.type = type;
    const quint64 value = address.toUInt64();
    for (int i = 0; i < 6; ++i)
        result.a.val[i] = uint8_t(value >> (8 * i));
    return result;
}

QBluetoothUuid fromZephyr(const struct bt_uuid *uuid)
{
    switch (uuid->type) {
    case BT_UUID_TYPE_16:
        return QBluetoothUuid(quint16(BT_UUID_16(uuid)->val));
    case BT_UUID_TYPE_32:
        return QBluetoothUuid(quint32(BT_UUID_32(uuid)->val));
    case BT_UUID_TYPE_128:
        // Zephyr keeps the 128-bit value in little-endian byte order.
        return QBluetoothUuid(QUuid::fromBytes(BT_UUID_128(uuid)->val, QSysInfo::LittleEndian));
    }
    return QBluetoothUuid();
}

ZephyrUuid toZephyr(const QBluetoothUuid &uuid)
{
    ZephyrUuid result{};
    bool ok = false;
    if (const quint16 u16 = uuid.toUInt16(&ok); ok) {
        result.u16.uuid.type = BT_UUID_TYPE_16;
        result.u16.val = u16;
    } else if (const quint32 u32 = uuid.toUInt32(&ok); ok) {
        result.u32.uuid.type = BT_UUID_TYPE_32;
        result.u32.val = u32;
    } else {
        result.u128.uuid.type = BT_UUID_TYPE_128;
        const QUuid::Id128Bytes bytes = uuid.toBytes(QSysInfo::LittleEndian);
        memcpy(result.u128.val, bytes.data, sizeof(result.u128.val));
    }
    return result;
}

void rememberAddressType(const bt_addr_le_t &address)
{
    addressTypes().insert(fromZephyr(address).toUInt64(), address.type);
}

bool addressTypeSeen(const QBluetoothAddress &address, uint8_t *type)
{
    const auto it = addressTypes().constFind(address.toUInt64());
    if (it == addressTypes().cend())
        return false;
    *type = *it;
    return true;
}

} // namespace QtZephyrBluetooth

QT_END_NAMESPACE
