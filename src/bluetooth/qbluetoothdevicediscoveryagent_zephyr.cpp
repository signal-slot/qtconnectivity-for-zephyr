// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

// Device discovery on Zephyr: an active Bluetooth Low Energy scan. Zephyr's
// host has no classic inquiry for Qt to use. Compiled in the Zephyr build
// of the application (see zephyr/qzephyrbluetooth_p.h).

#include "qbluetoothdevicediscoveryagent.h"
#include "qbluetoothdevicediscoveryagent_p.h"
#include "zephyr/qzephyrbluetooth_p.h"

#include <QtCore/qendian.h>
#include <QtCore/qsysinfo.h>
#include <QtCore/quuid.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>

QT_BEGIN_NAMESPACE

using namespace QtZephyrBluetooth;

namespace {

// Zephyr has one scan at a time; this is the agent it is for. Qt's thread
// only.
QBluetoothDeviceDiscoveryAgentPrivate *scanningAgent = nullptr;

// From Zephyr's Bluetooth thread: copy the report and hand it to Qt's thread.
void scanCallback(const bt_addr_le_t *addr, int8_t rssi, uint8_t advType,
                  struct net_buf_simple *ad)
{
    Q_UNUSED(advType);
    const bt_addr_le_t address = *addr;
    QByteArray data(reinterpret_cast<const char *>(ad->data), ad->len);
    postToQt([address, rssi, data = std::move(data)] {
        rememberAddressType(address);
        if (scanningAgent)
            scanningAgent->scanReport(fromZephyr(address), rssi, data);
    });
}

// The advertising data of a report: a list of [length][type][data].
struct AdvertisingData
{
    QString name;
    bool completeName = false;
    QList<QBluetoothUuid> uuids;
    QMultiHash<quint16, QByteArray> manufacturerData;
    QMultiHash<QBluetoothUuid, QByteArray> serviceData;
};

AdvertisingData parse(const QByteArray &bytes)
{
    AdvertisingData result;
    const auto *p = reinterpret_cast<const uchar *>(bytes.constData());
    qsizetype i = 0;
    while (i + 1 < bytes.size()) {
        const int length = p[i];
        if (length == 0 || i + 1 + length > bytes.size())
            break;
        const uchar type = p[i + 1];
        const uchar *data = p + i + 2;
        const int size = length - 1;
        switch (type) {
        case BT_DATA_NAME_SHORTENED:
        case BT_DATA_NAME_COMPLETE:
            if (!result.completeName) {
                result.name = QString::fromUtf8(reinterpret_cast<const char *>(data), size);
                result.completeName = (type == BT_DATA_NAME_COMPLETE);
            }
            break;
        case BT_DATA_UUID16_SOME:
        case BT_DATA_UUID16_ALL:
            for (int j = 0; j + 2 <= size; j += 2)
                result.uuids.append(QBluetoothUuid(quint16(data[j] | data[j + 1] << 8)));
            break;
        case BT_DATA_UUID32_SOME:
        case BT_DATA_UUID32_ALL:
            for (int j = 0; j + 4 <= size; j += 4)
                result.uuids.append(QBluetoothUuid(qFromLittleEndian<quint32>(data + j)));
            break;
        case BT_DATA_UUID128_SOME:
        case BT_DATA_UUID128_ALL:
            for (int j = 0; j + 16 <= size; j += 16)
                result.uuids.append(QBluetoothUuid(QUuid::fromBytes(data + j, QSysInfo::LittleEndian)));
            break;
        case BT_DATA_MANUFACTURER_DATA:
            if (size >= 2) {
                result.manufacturerData.insert(qFromLittleEndian<quint16>(data),
                        QByteArray(reinterpret_cast<const char *>(data + 2), size - 2));
            }
            break;
        case BT_DATA_SVC_DATA16:
            if (size >= 2) {
                result.serviceData.insert(QBluetoothUuid(qFromLittleEndian<quint16>(data)),
                        QByteArray(reinterpret_cast<const char *>(data + 2), size - 2));
            }
            break;
        case BT_DATA_SVC_DATA32:
            if (size >= 4) {
                result.serviceData.insert(QBluetoothUuid(qFromLittleEndian<quint32>(data)),
                        QByteArray(reinterpret_cast<const char *>(data + 4), size - 4));
            }
            break;
        case BT_DATA_SVC_DATA128:
            if (size >= 16) {
                result.serviceData.insert(
                        QBluetoothUuid(QUuid::fromBytes(data, QSysInfo::LittleEndian)),
                        QByteArray(reinterpret_cast<const char *>(data + 16), size - 16));
            }
            break;
        default:
            break;
        }
        i += 1 + length;
    }
    return result;
}

} // namespace

QBluetoothDeviceDiscoveryAgentPrivate::QBluetoothDeviceDiscoveryAgentPrivate(
        const QBluetoothAddress &deviceAdapter, QBluetoothDeviceDiscoveryAgent *parent)
    : q_ptr(parent)
{
    Q_UNUSED(deviceAdapter); // Zephyr has one controller.
}

QBluetoothDeviceDiscoveryAgentPrivate::~QBluetoothDeviceDiscoveryAgentPrivate()
{
    if (active) {
        bt_le_scan_stop();
        scanningAgent = nullptr;
    }
}

bool QBluetoothDeviceDiscoveryAgentPrivate::isActive() const
{
    return active;
}

QBluetoothDeviceDiscoveryAgent::DiscoveryMethods QBluetoothDeviceDiscoveryAgent::supportedDiscoveryMethods()
{
    return QBluetoothDeviceDiscoveryAgent::LowEnergyMethod;
}

void QBluetoothDeviceDiscoveryAgentPrivate::start(QBluetoothDeviceDiscoveryAgent::DiscoveryMethods methods)
{
    Q_Q(QBluetoothDeviceDiscoveryAgent);
    Q_UNUSED(methods); // QBluetoothDeviceDiscoveryAgent::start() refuses what is not supported.

    if (!enable()) {
        lastError = QBluetoothDeviceDiscoveryAgent::PoweredOffError;
        errorString = QBluetoothDeviceDiscoveryAgent::tr("Bluetooth cannot be enabled");
        emit q->errorOccurred(lastError);
        return;
    }
    if (scanningAgent && scanningAgent != this) {
        lastError = QBluetoothDeviceDiscoveryAgent::InputOutputError;
        errorString = QBluetoothDeviceDiscoveryAgent::tr("Another device discovery is running");
        emit q->errorOccurred(lastError);
        return;
    }

    discoveredDevices.clear();
    // Active, for the scan responses. No duplicate filter: the reports of a
    // known device carry its new RSSI (deviceUpdated()). Zephyr's
    // BT_LE_SCAN_ACTIVE is a C compound literal, which C++ does not have.
    const struct bt_le_scan_param param = BT_LE_SCAN_PARAM_INIT(
            BT_LE_SCAN_TYPE_ACTIVE, BT_LE_SCAN_OPT_NONE, BT_GAP_SCAN_FAST_INTERVAL,
            BT_GAP_SCAN_FAST_WINDOW);
    const int err = bt_le_scan_start(&param, scanCallback);
    if (err) {
        qCWarning(QT_BT_ZEPHYR) << "bt_le_scan_start() failed:" << err;
        lastError = QBluetoothDeviceDiscoveryAgent::InputOutputError;
        errorString = QBluetoothDeviceDiscoveryAgent::tr("Cannot start the scan (%1)").arg(err);
        emit q->errorOccurred(lastError);
        return;
    }
    active = true;
    scanningAgent = this;
    lastError = QBluetoothDeviceDiscoveryAgent::NoError;
    errorString.clear();

    if (lowEnergySearchTimeout > 0) {
        if (!scanTimer) {
            scanTimer = new QTimer(q);
            scanTimer->setSingleShot(true);
            QObject::connect(scanTimer, &QTimer::timeout, q, [this] { finishScan(); });
        }
        scanTimer->start(lowEnergySearchTimeout);
    }
}

void QBluetoothDeviceDiscoveryAgentPrivate::stop()
{
    Q_Q(QBluetoothDeviceDiscoveryAgent);
    if (!active)
        return;
    bt_le_scan_stop();
    active = false;
    scanningAgent = nullptr;
    if (scanTimer)
        scanTimer->stop();
    emit q->canceled();
}

void QBluetoothDeviceDiscoveryAgentPrivate::finishScan()
{
    Q_Q(QBluetoothDeviceDiscoveryAgent);
    if (!active)
        return;
    bt_le_scan_stop();
    active = false;
    scanningAgent = nullptr;
    emit q->finished();
}

void QBluetoothDeviceDiscoveryAgentPrivate::scanReport(const QBluetoothAddress &address,
                                                       qint16 rssi, const QByteArray &data)
{
    Q_Q(QBluetoothDeviceDiscoveryAgent);
    if (!active)
        return;
    const AdvertisingData ad = parse(data);

    for (qsizetype i = 0; i < discoveredDevices.size(); ++i) {
        QBluetoothDeviceInfo &info = discoveredDevices[i];
        if (info.address() != address)
            continue;
        // A scan response, or a new advertisement of a known device.
        QBluetoothDeviceInfo::Fields fields = QBluetoothDeviceInfo::Field::None;
        if (info.rssi() != rssi) {
            info.setRssi(rssi);
            fields |= QBluetoothDeviceInfo::Field::RSSI;
        }
        // A new name or new service UUIDs make it a changed device, which
        // deviceDiscovered() reports again (as on the other platforms);
        // deviceUpdated() has fields for the rest only.
        bool changed = false;
        if (!ad.name.isEmpty() && info.name() != ad.name) {
            info.setName(ad.name);
            changed = true;
        }
        QList<QBluetoothUuid> uuids = info.serviceUuids();
        for (const QBluetoothUuid &uuid : ad.uuids) {
            if (!uuids.contains(uuid)) {
                uuids.append(uuid);
                changed = true;
            }
        }
        if (uuids.size() != info.serviceUuids().size())
            info.setServiceUuids(uuids);
        for (auto it = ad.manufacturerData.cbegin(); it != ad.manufacturerData.cend(); ++it) {
            if (info.setManufacturerData(it.key(), it.value()))
                fields |= QBluetoothDeviceInfo::Field::ManufacturerData;
        }
        for (auto it = ad.serviceData.cbegin(); it != ad.serviceData.cend(); ++it) {
            if (info.setServiceData(it.key(), it.value()))
                fields |= QBluetoothDeviceInfo::Field::ServiceData;
        }
        if (changed)
            emit q->deviceDiscovered(info);
        if (fields != QBluetoothDeviceInfo::Field::None)
            emit q->deviceUpdated(info, fields);
        return;
    }

    QBluetoothDeviceInfo info(address, ad.name, 0);
    info.setCoreConfigurations(QBluetoothDeviceInfo::LowEnergyCoreConfiguration);
    info.setRssi(rssi);
    info.setServiceUuids(ad.uuids);
    for (auto it = ad.manufacturerData.cbegin(); it != ad.manufacturerData.cend(); ++it)
        info.setManufacturerData(it.key(), it.value());
    for (auto it = ad.serviceData.cbegin(); it != ad.serviceData.cend(); ++it)
        info.setServiceData(it.key(), it.value());
    info.setCached(false);
    discoveredDevices.append(info);
    emit q->deviceDiscovered(info);
}

QT_END_NAMESPACE
