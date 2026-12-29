// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

// The local device on Zephyr: the one controller of Zephyr's Bluetooth host,
// its identity address and its name. Pairing is not supported yet. Compiled
// in the Zephyr build of the application (see zephyr/qzephyrbluetooth_p.h).

#include "qbluetoothlocaldevice.h"
#include "qbluetoothlocaldevice_p.h"
#include "qbluetoothhostinfo.h"
#include "zephyr/qzephyrbluetooth_p.h"

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>

QT_BEGIN_NAMESPACE

using namespace QtZephyrBluetooth;

extern void registerQBluetoothLocalDeviceMetaType();

namespace {

QBluetoothAddress identityAddress()
{
    bt_addr_le_t addresses[CONFIG_BT_ID_MAX];
    size_t count = CONFIG_BT_ID_MAX;
    bt_id_get(addresses, &count);
    return count ? fromZephyr(addresses[0]) : QBluetoothAddress();
}

void addConnected(struct bt_conn *conn, void *data)
{
    struct bt_conn_info info;
    if (bt_conn_get_info(conn, &info) == 0 && info.state == BT_CONN_STATE_CONNECTED)
        static_cast<QList<QBluetoothAddress> *>(data)->append(fromZephyr(*info.le.dst));
}

} // namespace

QBluetoothLocalDevicePrivate::QBluetoothLocalDevicePrivate(QBluetoothLocalDevice *q,
                                                           const QBluetoothAddress &address)
    : q_ptr(q), requestedAddress(address)
{
}

bool QBluetoothLocalDevicePrivate::isValid() const
{
    if (!enable())
        return false;
    return requestedAddress.isNull() || requestedAddress == identityAddress();
}

QBluetoothLocalDevice::QBluetoothLocalDevice(QObject *parent)
    : QObject(parent), d_ptr(new QBluetoothLocalDevicePrivate(this))
{
    registerQBluetoothLocalDeviceMetaType();
}

QBluetoothLocalDevice::QBluetoothLocalDevice(const QBluetoothAddress &address, QObject *parent)
    : QObject(parent), d_ptr(new QBluetoothLocalDevicePrivate(this, address))
{
    registerQBluetoothLocalDeviceMetaType();
}

QString QBluetoothLocalDevice::name() const
{
    return isValid() ? QString::fromUtf8(bt_get_name()) : QString();
}

QBluetoothAddress QBluetoothLocalDevice::address() const
{
    return isValid() ? identityAddress() : QBluetoothAddress();
}

void QBluetoothLocalDevice::powerOn()
{
    if (enable())
        emit hostModeStateChanged(hostMode());
}

void QBluetoothLocalDevice::setHostMode(QBluetoothLocalDevice::HostMode mode)
{
    // Zephyr's host is on once enabled; bt_disable() would end every
    // connection of the application, not only Qt's.
    if (mode != HostPoweredOff)
        powerOn();
}

QBluetoothLocalDevice::HostMode QBluetoothLocalDevice::hostMode() const
{
    return isValid() ? HostConnectable : HostPoweredOff;
}

QList<QBluetoothAddress> QBluetoothLocalDevice::connectedDevices() const
{
    QList<QBluetoothAddress> devices;
    if (isValid())
        bt_conn_foreach(BT_CONN_TYPE_LE, addConnected, &devices);
    return devices;
}

QList<QBluetoothHostInfo> QBluetoothLocalDevice::allDevices()
{
    QList<QBluetoothHostInfo> devices;
    if (enable()) {
        QBluetoothHostInfo info;
        info.setAddress(identityAddress());
        info.setName(QString::fromUtf8(bt_get_name()));
        devices.append(info);
    }
    return devices;
}

void QBluetoothLocalDevice::requestPairing(const QBluetoothAddress &address, Pairing pairing)
{
    Q_UNUSED(address);
    Q_UNUSED(pairing);
    QMetaObject::invokeMethod(this, "errorOccurred", Qt::QueuedConnection,
                              Q_ARG(QBluetoothLocalDevice::Error,
                                    QBluetoothLocalDevice::PairingError));
}

QBluetoothLocalDevice::Pairing QBluetoothLocalDevice::pairingStatus(
        const QBluetoothAddress &address) const
{
    Q_UNUSED(address);
    return Unpaired;
}

QT_END_NAMESPACE
