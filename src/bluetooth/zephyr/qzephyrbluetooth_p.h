// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#ifndef QZEPHYRBLUETOOTH_P_H
#define QZEPHYRBLUETOOTH_P_H

//
//  W A R N I N G
//  -------------
//
// This file is not part of the Qt API.  It exists purely as an
// implementation detail.  This header file may change from version to
// version without notice, or even be removed.
//
// We mean it.
//

// What the Zephyr backend of Qt Bluetooth shares. It includes Zephyr's
// headers, whose structures depend on the application's Kconfig, so it is
// compiled in the Zephyr build of the application, not in Qt's build
// (see the ZEPHYR branch of src/bluetooth/CMakeLists.txt).

#include <QtBluetooth/qbluetoothaddress.h>
#include <QtBluetooth/qbluetoothuuid.h>
#include <QtCore/qloggingcategory.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/uuid.h>

#include <functional>

QT_BEGIN_NAMESPACE

Q_DECLARE_LOGGING_CATEGORY(QT_BT_ZEPHYR)

namespace QtZephyrBluetooth {

// Enables Zephyr's Bluetooth host the first time (bt_enable() waits until
// the controller is ready). Qt's thread only. False when it cannot be
// enabled.
bool enable();

// Zephyr calls the application from its own Bluetooth threads, while Qt
// runs in its own thread (and is built without threads on most boards).
// postToQt() may be called from any thread: it queues fn and wakes the event
// dispatcher of the application's thread, where fn runs from an event, in
// the order the calls were made.
void postToQt(std::function<void()> &&fn);

QBluetoothAddress fromZephyr(const bt_addr_le_t &address);
bt_addr_le_t toZephyr(const QBluetoothAddress &address, uint8_t type);
QBluetoothUuid fromZephyr(const struct bt_uuid *uuid);

// A UUID in Zephyr's form, in its shortest size.
union ZephyrUuid {
    struct bt_uuid uuid;
    struct bt_uuid_16 u16;
    struct bt_uuid_32 u32;
    struct bt_uuid_128 u128;
};
ZephyrUuid toZephyr(const QBluetoothUuid &uuid);

// The address type (BT_ADDR_LE_PUBLIC, BT_ADDR_LE_RANDOM, ...) a device used
// in the last scan that saw it. A connection to a device needs its type, and
// QBluetoothDeviceInfo does not carry it. Qt's thread only.
void rememberAddressType(const bt_addr_le_t &address);
bool addressTypeSeen(const QBluetoothAddress &address, uint8_t *type);

} // namespace QtZephyrBluetooth

QT_END_NAMESPACE

#endif // QZEPHYRBLUETOOTH_P_H
