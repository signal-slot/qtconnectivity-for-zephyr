// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

// The central role on Zephyr's Bluetooth host. Compiled in the Zephyr build
// of the application (see zephyr/qzephyrbluetooth_p.h).

#include "qlowenergycontroller_zephyr_p.h"
#include "qlowenergyserviceprivate_p.h"
#include "zephyr/qzephyrbluetooth_p.h"

#include <QtBluetooth/qlowenergyconnectionparameters.h>
#include <QtCore/qendian.h>
#include <QtCore/qhash.h>

#include <cerrno>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>

QT_BEGIN_NAMESPACE

using namespace QtZephyrBluetooth;

extern void registerQLowEnergyControllerMetaType();

namespace QtZephyrBluetooth {

// Zephyr's parameters of a request, and the request they belong to: Zephyr
// passes the parameters back to the callback, which finds its request here.
template <typename P, typename Op>
struct Params
{
    P params;
    Op *op;
};

struct Sub;

// What Zephyr may still use after the controller is gone: the connection and
// the parameters of its requests and subscriptions. A controller deleted
// while connected leaves its Gatt behind until the connection has ended.
struct Gatt
{
    QLowEnergyControllerPrivateZephyr *owner;
    struct bt_conn *conn = nullptr;
    QHash<uint16_t, Sub *> subscriptions; // by value handle
    Params<bt_gatt_exchange_params, Gatt> exchange{};
};

// What a discovery found: a service (handle, endHandle, uuid), a
// characteristic (handle of its declaration, valueHandle, properties, uuid)
// or another attribute (handle, uuid).
struct Found
{
    uint16_t handle;
    uint16_t endHandle;
    uint16_t valueHandle;
    uint8_t properties;
    QBluetoothUuid uuid;
};

struct DiscoverOp
{
    Params<bt_gatt_discover_params, DiscoverOp> p{};
    Gatt *gatt;
    QList<Found> found; // Zephyr's thread, until the discovery ends
    std::function<void(const QList<Found> &)> done;
};

struct ReadOp
{
    Params<bt_gatt_read_params, ReadOp> p{};
    Gatt *gatt;
    QByteArray data; // Zephyr's thread, until the read ends
    std::function<void(uint8_t, const QByteArray &)> done;
};

struct WriteOp
{
    Params<bt_gatt_write_params, WriteOp> p{};
    Gatt *gatt;
    QByteArray data; // what Zephyr writes; it must live until the answer
    std::function<void(uint8_t)> done;
};

struct Sub
{
    Params<bt_gatt_subscribe_params, Sub> p{};
    Gatt *gatt;
    QLowEnergyHandle charHandle;
    QLowEnergyHandle descriptorHandle;
    QByteArray newValue;
};

} // namespace QtZephyrBluetooth

namespace {

// The controllers that may have a connection, and the Gatt of deleted
// controllers whose connection has not ended yet. Qt's thread only.
QList<QLowEnergyControllerPrivateZephyr *> controllers;
QList<Gatt *> leftBehind;

void deleteGatt(Gatt *gatt)
{
    qDeleteAll(gatt->subscriptions);
    if (gatt->conn)
        bt_conn_unref(gatt->conn);
    delete gatt;
}

// Ends the requests in Qt's thread. A request whose controller is gone ends
// without effect.
template <typename Op, typename... Args>
void finish(Op *op, Args... args)
{
    if (op->gatt->owner)
        op->done(args...);
    delete op;
}

// Zephyr's callbacks, in its Bluetooth threads.

uint8_t discoverCallback(struct bt_conn *, const struct bt_gatt_attr *attr,
                         struct bt_gatt_discover_params *params)
{
    DiscoverOp *op = reinterpret_cast<Params<bt_gatt_discover_params, DiscoverOp> *>(params)->op;
    if (!attr) {
        postToQt([op] {
            Gatt *gatt = op->gatt;
            finish(op, op->found);
            if (gatt->owner)
                gatt->owner->requestFinished();
        });
        return BT_GATT_ITER_STOP;
    }
    Found found{attr->handle, 0, 0, 0, {}};
    switch (params->type) {
    case BT_GATT_DISCOVER_PRIMARY: {
        const auto *service = static_cast<const struct bt_gatt_service_val *>(attr->user_data);
        found.endHandle = service->end_handle;
        found.uuid = fromZephyr(service->uuid);
        break;
    }
    case BT_GATT_DISCOVER_CHARACTERISTIC: {
        const auto *chrc = static_cast<const struct bt_gatt_chrc *>(attr->user_data);
        found.valueHandle = chrc->value_handle;
        found.properties = chrc->properties;
        found.uuid = fromZephyr(chrc->uuid);
        break;
    }
    default:
        found.uuid = fromZephyr(attr->uuid);
        break;
    }
    op->found.append(found);
    return BT_GATT_ITER_CONTINUE;
}

uint8_t readCallback(struct bt_conn *, uint8_t err, struct bt_gatt_read_params *params,
                     const void *data, uint16_t length)
{
    ReadOp *op = reinterpret_cast<Params<bt_gatt_read_params, ReadOp> *>(params)->op;
    if (!err && data) {
        op->data.append(static_cast<const char *>(data), length);
        return BT_GATT_ITER_CONTINUE;
    }
    postToQt([op, err] {
        Gatt *gatt = op->gatt;
        finish(op, err, op->data);
        if (gatt->owner)
            gatt->owner->requestFinished();
    });
    return BT_GATT_ITER_STOP;
}

void writeCallback(struct bt_conn *, uint8_t err, struct bt_gatt_write_params *params)
{
    WriteOp *op = reinterpret_cast<Params<bt_gatt_write_params, WriteOp> *>(params)->op;
    postToQt([op, err] {
        Gatt *gatt = op->gatt;
        finish(op, err);
        if (gatt->owner)
            gatt->owner->requestFinished();
    });
}

uint8_t notifyCallback(struct bt_conn *, struct bt_gatt_subscribe_params *params,
                       const void *data, uint16_t length)
{
    // No data: the subscription has ended (subscribeCallback() follows,
    // or the connection has ended).
    if (!data)
        return BT_GATT_ITER_STOP;
    Sub *sub = reinterpret_cast<Params<bt_gatt_subscribe_params, Sub> *>(params)->op;
    Gatt *gatt = sub->gatt;
    const uint16_t valueHandle = params->value_handle;
    QByteArray value(static_cast<const char *>(data), length);
    postToQt([gatt, valueHandle, value = std::move(value)] {
        if (gatt->owner)
            gatt->owner->notified(valueHandle, value);
    });
    return BT_GATT_ITER_CONTINUE;
}

// After the write of the client characteristic configuration descriptor,
// for a subscription and for its end.
void subscribeCallback(struct bt_conn *, uint8_t err, struct bt_gatt_subscribe_params *params)
{
    Sub *sub = reinterpret_cast<Params<bt_gatt_subscribe_params, Sub> *>(params)->op;
    postToQt([sub, err] {
        Gatt *gatt = sub->gatt;
        // Zephyr has let go of a subscription that failed or ended.
        const bool ended = err || sub->p.params.value == 0;
        if (gatt->owner)
            gatt->owner->subscriptionWritten(sub, err);
        if (ended) {
            if (gatt->subscriptions.value(sub->p.params.value_handle) == sub)
                gatt->subscriptions.remove(sub->p.params.value_handle);
            delete sub;
        }
        if (gatt->owner)
            gatt->owner->requestFinished();
    });
}

void exchangeCallback(struct bt_conn *, uint8_t err, struct bt_gatt_exchange_params *params)
{
    Gatt *gatt = reinterpret_cast<Params<bt_gatt_exchange_params, Gatt> *>(params)->op;
    postToQt([gatt, err] {
        if (gatt->owner && !err)
            gatt->owner->mtuExchanged();
    });
}

Gatt *gattOf(struct bt_conn *conn, QLowEnergyControllerPrivateZephyr **owner)
{
    for (QLowEnergyControllerPrivateZephyr *c : std::as_const(controllers)) {
        if (c->connection() == conn) {
            *owner = c;
            return nullptr;
        }
    }
    *owner = nullptr;
    for (Gatt *gatt : std::as_const(leftBehind)) {
        if (gatt->conn == conn)
            return gatt;
    }
    return nullptr;
}

void connectedCallback(struct bt_conn *conn, uint8_t err)
{
    bt_conn_ref(conn);
    postToQt([conn, err] {
        QLowEnergyControllerPrivateZephyr *owner;
        if (Gatt *gatt = gattOf(conn, &owner)) {
            // Its controller is gone: end what the connection attempt left.
            if (err) {
                leftBehind.removeOne(gatt);
                deleteGatt(gatt);
            } else {
                bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
            }
        } else if (owner) {
            owner->connected(conn, err);
        }
        bt_conn_unref(conn);
    });
}

void disconnectedCallback(struct bt_conn *conn, uint8_t reason)
{
    bt_conn_ref(conn);
    postToQt([conn, reason] {
        QLowEnergyControllerPrivateZephyr *owner;
        if (Gatt *gatt = gattOf(conn, &owner)) {
            leftBehind.removeOne(gatt);
            deleteGatt(gatt);
        } else if (owner) {
            owner->disconnected(conn, reason);
        }
        bt_conn_unref(conn);
    });
}

void paramUpdatedCallback(struct bt_conn *conn, uint16_t interval, uint16_t latency,
                          uint16_t timeout)
{
    bt_conn_ref(conn);
    postToQt([conn, interval, latency, timeout] {
        QLowEnergyControllerPrivateZephyr *owner;
        if (!gattOf(conn, &owner) && owner)
            owner->connectionParametersUpdated(interval, latency, timeout);
        bt_conn_unref(conn);
    });
}

} // namespace

BT_CONN_CB_DEFINE(qtBluetoothConnectionCallbacks) = {
    .connected = connectedCallback,
    .disconnected = disconnectedCallback,
    .le_param_updated = paramUpdatedCallback,
};

QLowEnergyControllerPrivateZephyr::QLowEnergyControllerPrivateZephyr()
    : gatt(new Gatt{this})
{
    registerQLowEnergyControllerMetaType();
    gatt->exchange.op = gatt;
    gatt->exchange.params.func = exchangeCallback;
    controllers.append(this);
}

QLowEnergyControllerPrivateZephyr::~QLowEnergyControllerPrivateZephyr()
{
    controllers.removeOne(this);
    gatt->owner = nullptr;
    if (gatt->conn) {
        // Zephyr still has the connection and the parameters of its
        // requests: the Gatt goes when Zephyr reports the end of the
        // connection (or of the attempt), which it always does. If it is
        // ending already, bt_conn_disconnect() fails, and that report is
        // on its way.
        bt_conn_disconnect(gatt->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        leftBehind.append(gatt);
    } else {
        deleteGatt(gatt);
    }
}

void QLowEnergyControllerPrivateZephyr::init()
{
}

struct bt_conn *QLowEnergyControllerPrivateZephyr::connection() const
{
    return gatt->conn;
}

void QLowEnergyControllerPrivateZephyr::connectToDevice()
{
    if (!enable()) {
        setError(QLowEnergyController::InvalidBluetoothAdapterError);
        setState(QLowEnergyController::UnconnectedState);
        return;
    }
    uint8_t type = addressType == QLowEnergyController::RandomAddress ? BT_ADDR_LE_RANDOM
                                                                      : BT_ADDR_LE_PUBLIC;
    // The type the device advertised with, if a scan saw it.
    addressTypeSeen(remoteDevice, &type);
    const bt_addr_le_t peer = toZephyr(remoteDevice, type);

    setState(QLowEnergyController::ConnectingState);
    struct bt_conn *conn = nullptr;
    // Zephyr's BT_CONN_LE_CREATE_CONN and BT_LE_CONN_PARAM_DEFAULT, which
    // are C compound literals; C++ does not have them.
    const struct bt_conn_le_create_param create = BT_CONN_LE_CREATE_PARAM_INIT(
            BT_CONN_LE_OPT_NONE, BT_GAP_SCAN_FAST_INTERVAL, BT_GAP_SCAN_FAST_INTERVAL);
    const struct bt_le_conn_param param = BT_LE_CONN_PARAM_INIT(
            BT_GAP_INIT_CONN_INT_MIN, BT_GAP_INIT_CONN_INT_MAX, 0, BT_GAP_MS_TO_CONN_TIMEOUT(4000));
    const int err = bt_conn_le_create(&peer, &create, &param, &conn);
    if (err) {
        qCWarning(QT_BT_ZEPHYR) << "bt_conn_le_create() failed:" << err;
        setError(QLowEnergyController::ConnectionError);
        setState(QLowEnergyController::UnconnectedState);
        return;
    }
    gatt->conn = conn;
}

void QLowEnergyControllerPrivateZephyr::connected(struct bt_conn *conn, uint8_t err)
{
    Q_Q(QLowEnergyController);
    if (conn != gatt->conn)
        return;
    if (err) {
        // Also the end of an attempt that disconnectFromDevice() cancelled.
        if (state == QLowEnergyController::ConnectingState) {
            qCWarning(QT_BT_ZEPHYR) << "Connection failed, HCI error" << err;
            setError(QLowEnergyController::ConnectionError);
        }
        bt_conn_unref(gatt->conn);
        gatt->conn = nullptr;
        setState(QLowEnergyController::UnconnectedState);
        return;
    }
    // Closing: connected before the cancel took effect; disconnected()
    // follows.
    if (state != QLowEnergyController::ConnectingState)
        return;
    // The largest ATT MTU both sides support; mtuChanged() follows.
    if (const int mtuErr = bt_gatt_exchange_mtu(conn, &gatt->exchange.params))
        qCDebug(QT_BT_ZEPHYR) << "bt_gatt_exchange_mtu() failed:" << mtuErr;
    setState(QLowEnergyController::ConnectedState);
    emit q->connected();
}

void QLowEnergyControllerPrivateZephyr::disconnectFromDevice()
{
    if (!gatt->conn) {
        setState(QLowEnergyController::UnconnectedState);
        return;
    }
    setState(QLowEnergyController::ClosingState);
    // An attempt to connect ends too; connected() then reports an error.
    // When the connection is ending already, this fails, and Zephyr's
    // report of the end is on its way: disconnected() ends it here.
    if (const int err = bt_conn_disconnect(gatt->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN))
        qCDebug(QT_BT_ZEPHYR) << "bt_conn_disconnect():" << err;
}

void QLowEnergyControllerPrivateZephyr::disconnected(struct bt_conn *conn, uint8_t reason)
{
    if (conn != gatt->conn)
        return;
    qCDebug(QT_BT_ZEPHYR) << "Disconnected, HCI reason" << reason;
    if (state != QLowEnergyController::ClosingState)
        setError(QLowEnergyController::RemoteHostClosedError);
    endConnection();
}

void QLowEnergyControllerPrivateZephyr::endConnection()
{
    Q_Q(QLowEnergyController);
    const QLowEnergyController::ControllerState oldState = state;
    // Zephyr has ended the requests and subscriptions of the connection:
    // it cancels them (calling their callbacks) before it calls
    // disconnectedCallback(), and their answers came through postToQt()
    // before this.
    qDeleteAll(gatt->subscriptions);
    gatt->subscriptions.clear();
    requests.clear();
    requestRunning = false;
    if (gatt->conn) {
        bt_conn_unref(gatt->conn);
        gatt->conn = nullptr;
    }
    invalidateServices();
    setState(QLowEnergyController::UnconnectedState);
    if (oldState != QLowEnergyController::UnconnectedState
            && oldState != QLowEnergyController::ConnectingState) {
        emit q->disconnected();
    }
}

void QLowEnergyControllerPrivateZephyr::enqueue(Request &&request)
{
    requests.append(std::move(request));
    if (!requestRunning)
        startNextRequest();
}

void QLowEnergyControllerPrivateZephyr::requestFinished()
{
    requestRunning = false;
    startNextRequest();
}

void QLowEnergyControllerPrivateZephyr::startNextRequest()
{
    while (!requestRunning && !requests.isEmpty()) {
        const Request request = requests.takeFirst();
        requestRunning = gatt->conn && request();
    }
}

void QLowEnergyControllerPrivateZephyr::discover(uint8_t type, uint16_t start, uint16_t end,
        std::function<void(const QList<Found> &)> &&done)
{
    enqueue([this, type, start, end, done = std::move(done)]() mutable {
        auto *op = new DiscoverOp;
        op->p.op = op;
        op->gatt = gatt;
        op->done = std::move(done);
        op->p.params.func = discoverCallback;
        op->p.params.type = type;
        op->p.params.start_handle = start;
        op->p.params.end_handle = end;
        const int err = bt_gatt_discover(gatt->conn, &op->p.params);
        if (err) {
            qCWarning(QT_BT_ZEPHYR) << "bt_gatt_discover() failed:" << err;
            op->done({});
            delete op;
            return false;
        }
        return true;
    });
}

void QLowEnergyControllerPrivateZephyr::read(uint16_t handle,
        std::function<void(uint8_t, const QByteArray &)> &&done)
{
    enqueue([this, handle, done = std::move(done)]() mutable {
        auto *op = new ReadOp;
        op->p.op = op;
        op->gatt = gatt;
        op->done = std::move(done);
        op->p.params.func = readCallback;
        op->p.params.handle_count = 1;
        op->p.params.single.handle = handle;
        op->p.params.single.offset = 0;
        const int err = bt_gatt_read(gatt->conn, &op->p.params);
        if (err) {
            qCWarning(QT_BT_ZEPHYR) << "bt_gatt_read() failed:" << err;
            op->done(BT_ATT_ERR_UNLIKELY, {});
            delete op;
            return false;
        }
        return true;
    });
}

void QLowEnergyControllerPrivateZephyr::write(uint16_t handle, const QByteArray &value,
                                              std::function<void(uint8_t)> &&done)
{
    enqueue([this, handle, value, done = std::move(done)]() mutable {
        auto *op = new WriteOp;
        op->p.op = op;
        op->gatt = gatt;
        op->data = value;
        op->done = std::move(done);
        op->p.params.func = writeCallback;
        op->p.params.handle = handle;
        op->p.params.offset = 0;
        op->p.params.data = op->data.constData();
        op->p.params.length = uint16_t(op->data.size());
        const int err = bt_gatt_write(gatt->conn, &op->p.params);
        if (err) {
            qCWarning(QT_BT_ZEPHYR) << "bt_gatt_write() failed:" << err;
            op->done(BT_ATT_ERR_UNLIKELY);
            delete op;
            return false;
        }
        return true;
    });
}

void QLowEnergyControllerPrivateZephyr::discoverServices()
{
    Q_Q(QLowEnergyController);
    discover(BT_GATT_DISCOVER_PRIMARY, BT_ATT_FIRST_ATTRIBUTE_HANDLE,
             BT_ATT_LAST_ATTRIBUTE_HANDLE, [this, q](const QList<Found> &found) {
        for (const Found &f : found) {
            if (serviceList.contains(f.uuid))
                continue; // Qt keeps one service per UUID.
            QSharedPointer<QLowEnergyServicePrivate> service(new QLowEnergyServicePrivate);
            service->uuid = f.uuid;
            service->startHandle = f.handle;
            service->endHandle = f.endHandle;
            service->setController(this);
            serviceList.insert(f.uuid, service);
            emit q->serviceDiscovered(f.uuid);
        }
        setState(QLowEnergyController::DiscoveredState);
        emit q->discoveryFinished();
    });
}

void QLowEnergyControllerPrivateZephyr::discoverServiceDetails(const QBluetoothUuid &uuid,
        QLowEnergyService::DiscoveryMode mode)
{
    const QSharedPointer<QLowEnergyServicePrivate> service = serviceList.value(uuid);
    if (!service)
        return;
    discover(BT_GATT_DISCOVER_CHARACTERISTIC, service->startHandle, service->endHandle,
             [this, service, mode](const QList<Found> &found) {
        for (const Found &f : found) {
            QLowEnergyServicePrivate::CharData data;
            data.valueHandle = f.valueHandle;
            data.uuid = f.uuid;
            data.properties = QLowEnergyCharacteristic::PropertyTypes(f.properties);
            service->characteristicList.insert(f.handle, data);
        }
        discoverDescriptors(service, mode);
    });
}

// The descriptors of a characteristic come after its value, up to the next
// characteristic or the end of the service. Zephyr's descriptor discovery
// (Find Information) lists every attribute of the range, so the
// declarations and values of the characteristics are left out here.
void QLowEnergyControllerPrivateZephyr::discoverDescriptors(
        const QSharedPointer<QLowEnergyServicePrivate> &service,
        QLowEnergyService::DiscoveryMode mode)
{
    uint16_t firstValue = 0;
    for (const auto &c : std::as_const(service->characteristicList)) {
        if (!firstValue || c.valueHandle < firstValue)
            firstValue = c.valueHandle;
    }
    auto next = [this, service, mode] {
        if (mode == QLowEnergyService::FullDiscovery)
            readValues(service);
        enqueue([service] {
            service->setState(QLowEnergyService::RemoteServiceDiscovered);
            return false;
        });
    };
    if (!firstValue || firstValue >= service->endHandle) {
        next();
        return;
    }
    discover(BT_GATT_DISCOVER_DESCRIPTOR, firstValue + 1, service->endHandle,
             [service, next](const QList<Found> &found) {
        for (const Found &f : found) {
            QLowEnergyHandle owner = 0;
            uint16_t ownerValue = 0;
            bool isCharacteristic = false;
            for (auto it = service->characteristicList.cbegin();
                 it != service->characteristicList.cend(); ++it) {
                if (f.handle == it.key() || f.handle == it->valueHandle) {
                    isCharacteristic = true;
                    break;
                }
                if (it->valueHandle < f.handle && it->valueHandle > ownerValue) {
                    owner = it.key();
                    ownerValue = it->valueHandle;
                }
            }
            if (isCharacteristic || !owner)
                continue;
            QLowEnergyServicePrivate::DescData data;
            data.uuid = f.uuid;
            service->characteristicList[owner].descriptorList.insert(f.handle, data);
        }
        next();
    });
}

// FullDiscovery: the values of the readable characteristics and of all
// descriptors, without signals, as the other backends do.
void QLowEnergyControllerPrivateZephyr::readValues(
        const QSharedPointer<QLowEnergyServicePrivate> &service)
{
    for (auto it = service->characteristicList.cbegin(); it != service->characteristicList.cend();
         ++it) {
        const QLowEnergyHandle charHandle = it.key();
        if (it->properties & QLowEnergyCharacteristic::Read) {
            read(it->valueHandle, [service, charHandle](uint8_t err, const QByteArray &value) {
                if (!err && service->characteristicList.contains(charHandle))
                    service->characteristicList[charHandle].value = value;
            });
        }
        for (auto d = it->descriptorList.cbegin(); d != it->descriptorList.cend(); ++d) {
            const QLowEnergyHandle descriptorHandle = d.key();
            read(descriptorHandle, [service, charHandle, descriptorHandle](uint8_t err,
                                                                           const QByteArray &value) {
                if (err || !service->characteristicList.contains(charHandle))
                    return;
                auto &descriptors = service->characteristicList[charHandle].descriptorList;
                if (descriptors.contains(descriptorHandle))
                    descriptors[descriptorHandle].value = value;
            });
        }
    }
}

void QLowEnergyControllerPrivateZephyr::readCharacteristic(
        const QSharedPointer<QLowEnergyServicePrivate> service, const QLowEnergyHandle charHandle)
{
    const uint16_t valueHandle = service->characteristicList.value(charHandle).valueHandle;
    read(valueHandle, [this, service, charHandle](uint8_t err, const QByteArray &value) {
        if (err) {
            qCWarning(QT_BT_ZEPHYR) << "Read of characteristic" << charHandle << "failed:" << err;
            service->setError(QLowEnergyService::CharacteristicReadError);
            return;
        }
        updateValueOfCharacteristic(charHandle, value, false);
        emit service->characteristicRead(characteristicForHandle(charHandle), value);
    });
}

void QLowEnergyControllerPrivateZephyr::readDescriptor(
        const QSharedPointer<QLowEnergyServicePrivate> service, const QLowEnergyHandle charHandle,
        const QLowEnergyHandle descriptorHandle)
{
    read(descriptorHandle, [this, service, charHandle, descriptorHandle](uint8_t err,
                                                                         const QByteArray &value) {
        if (err) {
            qCWarning(QT_BT_ZEPHYR) << "Read of descriptor" << descriptorHandle << "failed:" << err;
            service->setError(QLowEnergyService::DescriptorReadError);
            return;
        }
        updateValueOfDescriptor(charHandle, descriptorHandle, value, false);
        emit service->descriptorRead(descriptorForHandle(descriptorHandle), value);
    });
}

void QLowEnergyControllerPrivateZephyr::writeCharacteristic(
        const QSharedPointer<QLowEnergyServicePrivate> service, const QLowEnergyHandle charHandle,
        const QByteArray &newValue, QLowEnergyService::WriteMode mode)
{
    const QLowEnergyServicePrivate::CharData data = service->characteristicList.value(charHandle);
    const bool readable = data.properties & QLowEnergyCharacteristic::Read;
    switch (mode) {
    case QLowEnergyService::WriteWithResponse:
        write(data.valueHandle, newValue, [this, service, charHandle, newValue, readable](uint8_t err) {
            if (err) {
                qCWarning(QT_BT_ZEPHYR) << "Write of characteristic" << charHandle << "failed:" << err;
                service->setError(QLowEnergyService::CharacteristicWriteError);
                return;
            }
            // Only a readable value is kept, as the other backends do.
            if (readable)
                updateValueOfCharacteristic(charHandle, newValue, false);
            emit service->characteristicWritten(characteristicForHandle(charHandle), newValue);
        });
        break;
    case QLowEnergyService::WriteWithoutResponse:
        // No signal follows in this mode, not even an error.
        enqueue([this, valueHandle = data.valueHandle, charHandle, newValue, readable] {
            const int err = bt_gatt_write_without_response(gatt->conn, valueHandle,
                    newValue.constData(), uint16_t(newValue.size()), false);
            if (err)
                qCWarning(QT_BT_ZEPHYR) << "Write without response failed:" << err;
            else if (readable)
                updateValueOfCharacteristic(charHandle, newValue, false);
            return false;
        });
        break;
    case QLowEnergyService::WriteSigned:
        qCWarning(QT_BT_ZEPHYR) << "Signed writes are not supported";
        service->setError(QLowEnergyService::CharacteristicWriteError);
        break;
    }
}

void QLowEnergyControllerPrivateZephyr::writeDescriptor(
        const QSharedPointer<QLowEnergyServicePrivate> service, const QLowEnergyHandle charHandle,
        const QLowEnergyHandle descriptorHandle, const QByteArray &newValue)
{
    const QLowEnergyServicePrivate::CharData data = service->characteristicList.value(charHandle);
    const QBluetoothUuid uuid = data.descriptorList.value(descriptorHandle).uuid;
    const uint16_t config = newValue.size() >= 2
            ? qFromLittleEndian<quint16>(newValue.constData())
            : (newValue.size() == 1 ? uchar(newValue.at(0)) : 0);
    Sub *existing = gatt->subscriptions.value(data.valueHandle);

    // A plain write of the client characteristic configuration would enable
    // notifications on the remote side, but Zephyr drops notifications it
    // has no subscription for: subscribe and unsubscribe through Zephyr.
    if (uuid == QBluetoothUuid(QBluetoothUuid::DescriptorType::ClientCharacteristicConfiguration)
            && (config || existing)) {
        enqueue([this, service, charHandle, descriptorHandle, newValue, config,
                 valueHandle = data.valueHandle] {
            Sub *sub = gatt->subscriptions.value(valueHandle);
            int err;
            if (!config) {
                sub->newValue = newValue;
                err = bt_gatt_unsubscribe(gatt->conn, &sub->p.params);
            } else if (sub) {
                qCWarning(QT_BT_ZEPHYR) << "Characteristic" << charHandle
                                        << "is subscribed already; write 0 first";
                err = -EALREADY;
            } else {
                sub = new Sub;
                sub->p.op = sub;
                sub->gatt = gatt;
                sub->charHandle = charHandle;
                sub->descriptorHandle = descriptorHandle;
                sub->newValue = newValue;
                sub->p.params.notify = notifyCallback;
                sub->p.params.subscribe = subscribeCallback;
                sub->p.params.value_handle = valueHandle;
                sub->p.params.ccc_handle = descriptorHandle;
                sub->p.params.value = config;
                // Qt subscribes again on each connection; Zephyr would keep
                // the subscription of a bonded device otherwise.
                atomic_set_bit(sub->p.params.flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);
                gatt->subscriptions.insert(valueHandle, sub);
                err = bt_gatt_subscribe(gatt->conn, &sub->p.params);
                if (err) {
                    gatt->subscriptions.remove(valueHandle);
                    delete sub;
                }
            }
            if (err) {
                qCWarning(QT_BT_ZEPHYR) << "Subscription change failed:" << err;
                service->setError(QLowEnergyService::DescriptorWriteError);
                return false;
            }
            return true;
        });
        return;
    }

    write(descriptorHandle, newValue, [this, service, charHandle, descriptorHandle, newValue](uint8_t err) {
        if (err) {
            qCWarning(QT_BT_ZEPHYR) << "Write of descriptor" << descriptorHandle << "failed:" << err;
            service->setError(QLowEnergyService::DescriptorWriteError);
            return;
        }
        updateValueOfDescriptor(charHandle, descriptorHandle, newValue, false);
        emit service->descriptorWritten(descriptorForHandle(descriptorHandle), newValue);
    });
}

void QLowEnergyControllerPrivateZephyr::subscriptionWritten(Sub *sub, uint8_t err)
{
    const QSharedPointer<QLowEnergyServicePrivate> service = serviceForHandle(sub->charHandle);
    if (!service)
        return;
    if (err) {
        qCWarning(QT_BT_ZEPHYR) << "Write of descriptor" << sub->descriptorHandle << "failed:" << err;
        service->setError(QLowEnergyService::DescriptorWriteError);
        return;
    }
    updateValueOfDescriptor(sub->charHandle, sub->descriptorHandle, sub->newValue, false);
    emit service->descriptorWritten(descriptorForHandle(sub->descriptorHandle), sub->newValue);
}

void QLowEnergyControllerPrivateZephyr::notified(uint16_t valueHandle, const QByteArray &value)
{
    for (const auto &service : std::as_const(serviceList)) {
        for (auto it = service->characteristicList.cbegin();
             it != service->characteristicList.cend(); ++it) {
            if (it->valueHandle != valueHandle)
                continue;
            const QLowEnergyHandle charHandle = it.key();
            updateValueOfCharacteristic(charHandle, value, false);
            emit service->characteristicChanged(characteristicForHandle(charHandle), value);
            return;
        }
    }
}

void QLowEnergyControllerPrivateZephyr::mtuExchanged()
{
    Q_Q(QLowEnergyController);
    emit q->mtuChanged(mtu());
}

void QLowEnergyControllerPrivateZephyr::connectionParametersUpdated(uint16_t interval,
                                                                    uint16_t latency,
                                                                    uint16_t timeout)
{
    Q_Q(QLowEnergyController);
    QLowEnergyConnectionParameters params;
    // Zephyr's units: 1.25 ms for the interval, 10 ms for the timeout.
    params.setIntervalRange(interval * 1.25, interval * 1.25);
    params.setLatency(latency);
    params.setSupervisionTimeout(timeout * 10);
    emit q->connectionUpdated(params);
}

void QLowEnergyControllerPrivateZephyr::requestConnectionUpdate(
        const QLowEnergyConnectionParameters &params)
{
    if (!gatt->conn)
        return;
    const struct bt_le_conn_param param = BT_LE_CONN_PARAM_INIT(
            uint16_t(params.minimumInterval() / 1.25), uint16_t(params.maximumInterval() / 1.25),
            uint16_t(params.latency()), uint16_t(params.supervisionTimeout() / 10));
    if (const int err = bt_conn_le_param_update(gatt->conn, &param))
        qCWarning(QT_BT_ZEPHYR) << "bt_conn_le_param_update() failed:" << err;
}

void QLowEnergyControllerPrivateZephyr::startAdvertising(const QLowEnergyAdvertisingParameters &,
                                                         const QLowEnergyAdvertisingData &,
                                                         const QLowEnergyAdvertisingData &)
{
    qCWarning(QT_BT_ZEPHYR) << "The peripheral role is not supported yet";
    setError(QLowEnergyController::AdvertisingError);
}

void QLowEnergyControllerPrivateZephyr::stopAdvertising()
{
}

void QLowEnergyControllerPrivateZephyr::addToGenericAttributeList(const QLowEnergyServiceData &,
                                                                  QLowEnergyHandle)
{
}

int QLowEnergyControllerPrivateZephyr::mtu() const
{
    return gatt->conn ? int(bt_gatt_get_mtu(gatt->conn)) : -1;
}

QT_END_NAMESPACE
