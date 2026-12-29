// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#ifndef QLOWENERGYCONTROLLER_ZEPHYR_P_H
#define QLOWENERGYCONTROLLER_ZEPHYR_P_H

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

#include "qlowenergycontrollerbase_p.h"

#include <QtCore/qlist.h>

#include <cstdint>
#include <functional>

struct bt_conn;

QT_BEGIN_NAMESPACE

namespace QtZephyrBluetooth {
struct Found;
struct Gatt;
struct Sub;
}

// Both roles on Zephyr's Bluetooth host. Central: its GATT client; requests
// go to Zephyr one at a time, in the order they were made. Peripheral:
// advertising, and the local services in Zephyr's GATT server (a dynamic
// database). Zephyr's callbacks come back in Qt's thread
// (QtZephyrBluetooth::postToQt()).
//
// This header does not include Zephyr's: qlowenergycontroller.cpp, compiled
// in Qt's build, includes it. The implementation is compiled in the Zephyr
// build of the application (see zephyr/qzephyrbluetooth_p.h).
class QLowEnergyControllerPrivateZephyr final : public QLowEnergyControllerPrivate
{
public:
    QLowEnergyControllerPrivateZephyr();
    ~QLowEnergyControllerPrivateZephyr() override;

    void init() override;

    void connectToDevice() override;
    void disconnectFromDevice() override;

    void discoverServices() override;
    void discoverServiceDetails(const QBluetoothUuid &service,
                                QLowEnergyService::DiscoveryMode mode) override;

    void startAdvertising(const QLowEnergyAdvertisingParameters &params,
                          const QLowEnergyAdvertisingData &advertisingData,
                          const QLowEnergyAdvertisingData &scanResponseData) override;
    void stopAdvertising() override;

    void requestConnectionUpdate(const QLowEnergyConnectionParameters &params) override;

    void readCharacteristic(const QSharedPointer<QLowEnergyServicePrivate> service,
                            const QLowEnergyHandle charHandle) override;
    void readDescriptor(const QSharedPointer<QLowEnergyServicePrivate> service,
                        const QLowEnergyHandle charHandle,
                        const QLowEnergyHandle descriptorHandle) override;

    void writeCharacteristic(const QSharedPointer<QLowEnergyServicePrivate> service,
                             const QLowEnergyHandle charHandle,
                             const QByteArray &newValue,
                             QLowEnergyService::WriteMode mode) override;
    void writeDescriptor(const QSharedPointer<QLowEnergyServicePrivate> service,
                         const QLowEnergyHandle charHandle,
                         const QLowEnergyHandle descriptorHandle,
                         const QByteArray &newValue) override;

    void addToGenericAttributeList(const QLowEnergyServiceData &service,
                                   QLowEnergyHandle startHandle) override;

    int mtu() const override;

    // Zephyr's answers, in Qt's thread.
    struct bt_conn *connection() const;
    void connected(struct bt_conn *conn, uint8_t err);
    void disconnected(struct bt_conn *conn, uint8_t reason);
    void requestFinished();
    void subscriptionWritten(QtZephyrBluetooth::Sub *sub, uint8_t err);
    void notified(uint16_t valueHandle, const QByteArray &value);
    void mtuExchanged();
    void connectionParametersUpdated(uint16_t interval, uint16_t latency, uint16_t timeout);
    // Peripheral role.
    bool isAdvertising() const;
    void peripheralConnected(struct bt_conn *conn);
    void remoteWritten(QLowEnergyHandle handle, const QByteArray &value);

private:
    // A request to Zephyr. It returns true when an answer will come (which
    // calls requestFinished()), false when it is done already (or Zephyr
    // refused it).
    using Request = std::function<bool()>;
    void enqueue(Request &&request);
    void startNextRequest();

    void discover(uint8_t type, uint16_t start, uint16_t end,
                  std::function<void(const QList<QtZephyrBluetooth::Found> &)> &&done);
    void read(uint16_t handle, std::function<void(uint8_t, const QByteArray &)> &&done);
    void write(uint16_t handle, const QByteArray &value, std::function<void(uint8_t)> &&done);
    void discoverDescriptors(const QSharedPointer<QLowEnergyServicePrivate> &service,
                             QLowEnergyService::DiscoveryMode mode);
    void readValues(const QSharedPointer<QLowEnergyServicePrivate> &service);
    void endConnection();
    void removeLocalServices();
    void writeLocalCharacteristic(const QSharedPointer<QLowEnergyServicePrivate> &service,
                                  QLowEnergyHandle charHandle, const QByteArray &value);
    void writeLocal(QLowEnergyHandle handle, const QByteArray &value, bool notify);

    QtZephyrBluetooth::Gatt *gatt;
    QList<Request> requests;
    bool requestRunning = false;
};

QT_END_NAMESPACE

#endif // QLOWENERGYCONTROLLER_ZEPHYR_P_H
