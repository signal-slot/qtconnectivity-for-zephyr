// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

// The central role on Zephyr's Bluetooth host. Compiled in the Zephyr build
// of the application (see zephyr/qzephyrbluetooth_p.h).

#include "qlowenergycontroller_zephyr_p.h"
#include "qlowenergyserviceprivate_p.h"
#include "zephyr/qzephyrbluetooth_p.h"

#include <QtBluetooth/qlowenergyadvertisingdata.h>
#include <QtBluetooth/qlowenergyadvertisingparameters.h>
#include <QtBluetooth/qlowenergycharacteristicdata.h>
#include <QtBluetooth/qlowenergyconnectionparameters.h>
#include <QtBluetooth/qlowenergydescriptordata.h>
#include <QtBluetooth/qlowenergyservicedata.h>
#include <QtCore/qendian.h>
#include <QtCore/qhash.h>
#include <QtCore/qsysinfo.h>
#include <QtCore/quuid.h>

#include <cerrno>
#include <deque>
#include <vector>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>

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
struct LocalService;

// What Zephyr may still use after the controller is gone: the connection and
// the parameters of its requests and subscriptions. A controller deleted
// while connected leaves its Gatt behind until the connection has ended.
struct Gatt
{
    QLowEnergyControllerPrivateZephyr *owner;
    struct bt_conn *conn = nullptr;
    QHash<uint16_t, Sub *> subscriptions; // by value handle
    Params<bt_gatt_exchange_params, Gatt> exchange{};
    // Peripheral role: the local services registered with Zephyr, and the
    // advertising data while it advertises.
    QList<LocalService *> zephyrServices;
    bool advertising = false;
    quint64 peripheralId = 0; // see peripheralIds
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
// The controllers by an id that is never used again, for the events of
// their local services: Zephyr's callbacks post them for a controller that
// may be gone when they arrive. Qt's thread only.
QHash<quint64, QLowEnergyControllerPrivateZephyr *> peripheralIds;
quint64 lastPeripheralId = 0;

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
        } else if (!err) {
            // A central connected to us: the controller that advertises
            // (Zephyr advertises one set; the controller stopped). Other
            // connections are not Qt's.
            struct bt_conn_info info;
            if (bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_PERIPHERAL) {
                for (QLowEnergyControllerPrivateZephyr *c : std::as_const(controllers)) {
                    if (c->isAdvertising()) {
                        c->peripheralConnected(conn);
                        break;
                    }
                }
            }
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
    gatt->peripheralId = ++lastPeripheralId;
    peripheralIds.insert(gatt->peripheralId, this);
}

QLowEnergyControllerPrivateZephyr::~QLowEnergyControllerPrivateZephyr()
{
    controllers.removeOne(this);
    peripheralIds.remove(gatt->peripheralId);
    if (gatt->advertising)
        bt_le_adv_stop();
    removeLocalServices();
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
    // In the peripheral role the local services go too, as on the other
    // platforms: the application adds them again before it advertises.
    removeLocalServices();
    invalidateServices();
    if (role == QLowEnergyController::PeripheralRole)
        remoteDevice.clear();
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
    if (role == QLowEnergyController::PeripheralRole) {
        Q_UNUSED(mode);
        writeLocalCharacteristic(service, charHandle, newValue);
        return;
    }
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
    if (role == QLowEnergyController::PeripheralRole) {
        // Its new value, which a central reads; no signal, as on the other
        // platforms.
        service->characteristicList[charHandle].descriptorList[descriptorHandle].value = newValue;
        writeLocal(descriptorHandle, newValue, false);
        return;
    }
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

// Peripheral role.

namespace QtZephyrBluetooth {

// A characteristic value or a descriptor that Qt serves: the user data of
// its Zephyr attribute. Zephyr reads and writes it in its Bluetooth thread,
// Qt in its own: the value is under localLock.
struct LocalAttr
{
    quint64 owner; // peripheralId of its controller
    QLowEnergyHandle handle; // Qt's
    int minLength;
    int maxLength;
    QByteArray value;
};

// A service in Zephyr's GATT server, and what its attributes point to.
// std::deque: its elements do not move when it grows.
struct LocalService
{
    struct bt_gatt_service service{};
    std::vector<struct bt_gatt_attr> attrs;
    std::deque<ZephyrUuid> uuids;
    std::deque<struct bt_gatt_chrc> characteristics;
    std::deque<LocalAttr> values;
    std::deque<struct bt_gatt_ccc_managed_user_data> configurations;
    QHash<QLowEnergyHandle, const struct bt_gatt_attr *> attrOfHandle; // Qt's handle
    bool registered = false;
};

} // namespace QtZephyrBluetooth

namespace {

// Zephyr's Bluetooth threads are cooperative: on the one CPU that Zephyr's
// Bluetooth host runs on, Qt's thread does not run while they are in a
// callback below, except where a callback waits for localLock. Qt's thread
// unregisters a service before it deletes it and does not hold the lock
// across that, so a callback never sees its attribute deleted.
K_MUTEX_DEFINE(localLock);

void postWritten(quint64 owner, QLowEnergyHandle handle, const QByteArray &value)
{
    postToQt([owner, handle, value] {
        if (QLowEnergyControllerPrivateZephyr *c = peripheralIds.value(owner))
            c->remoteWritten(handle, value);
    });
}

// The GATT declarations. Zephyr's BT_UUID_GATT_* are compound literals,
// which C++ does not keep beyond the expression.
const struct bt_uuid_16 primaryUuid = BT_UUID_INIT_16(BT_UUID_GATT_PRIMARY_VAL);
const struct bt_uuid_16 secondaryUuid = BT_UUID_INIT_16(BT_UUID_GATT_SECONDARY_VAL);
const struct bt_uuid_16 includeUuid = BT_UUID_INIT_16(BT_UUID_GATT_INCLUDE_VAL);
const struct bt_uuid_16 characteristicUuid = BT_UUID_INIT_16(BT_UUID_GATT_CHRC_VAL);
const struct bt_uuid_16 configurationUuid = BT_UUID_INIT_16(BT_UUID_GATT_CCC_VAL);

// The client characteristic configurations (their user data) of the local
// services, with what Qt knows them by. Under localLock.
QHash<const void *, LocalAttr *> &configurationOwners()
{
    static QHash<const void *, LocalAttr *> owners;
    return owners;
}

ssize_t readLocalAttr(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                  uint16_t len, uint16_t offset)
{
    const auto *local = static_cast<const LocalAttr *>(attr->user_data);
    k_mutex_lock(&localLock, K_FOREVER);
    const QByteArray value = local->value;
    k_mutex_unlock(&localLock);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, value.constData(),
                             uint16_t(value.size()));
}

// A write of the remote central, as the other platforms take it: at an
// offset into the old value; a value of fixed length keeps the rest.
ssize_t writeLocalAttr(struct bt_conn *, const struct bt_gatt_attr *attr, const void *buf,
                       uint16_t len, uint16_t offset, uint8_t flags)
{
    auto *local = static_cast<LocalAttr *>(attr->user_data);
    // A part of a long write: Zephyr writes the whole value when the
    // central executes it.
    if (flags & BT_GATT_WRITE_FLAG_PREPARE)
        return offset > local->maxLength ? BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET) : 0;
    k_mutex_lock(&localLock, K_FOREVER);
    const QByteArray old = local->value;
    if (offset > old.size()) {
        k_mutex_unlock(&localLock);
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    QByteArray value = old.left(offset) + QByteArray(static_cast<const char *>(buf), len);
    if (local->minLength == local->maxLength && value.size() < local->minLength)
        value += old.mid(value.size(), local->maxLength - value.size());
    if (value.size() < local->minLength || value.size() > local->maxLength) {
        k_mutex_unlock(&localLock);
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }
    local->value = value;
    k_mutex_unlock(&localLock);
    postWritten(local->owner, local->handle, value);
    return len;
}

// A write of a client characteristic configuration, which Zephyr keeps per
// connection; Qt reports it as a descriptor write.
ssize_t configurationWritten(struct bt_conn *, const struct bt_gatt_attr *attr, uint16_t config)
{
    k_mutex_lock(&localLock, K_FOREVER);
    const LocalAttr *local = configurationOwners().value(attr->user_data);
    k_mutex_unlock(&localLock);
    if (local) {
        QByteArray value(2, Qt::Uninitialized);
        qToLittleEndian<quint16>(config, value.data());
        postWritten(local->owner, local->handle, value);
    }
    return sizeof(config);
}

uint16_t readPermissions(QLowEnergyCharacteristic::PropertyTypes properties,
                         QBluetooth::AttAccessConstraints constraints)
{
    if (!(properties & QLowEnergyCharacteristic::Read))
        return 0;
    if (constraints & (QBluetooth::AttAccessConstraint::AttAuthenticationRequired
                       | QBluetooth::AttAccessConstraint::AttAuthorizationRequired))
        return BT_GATT_PERM_READ_AUTHEN;
    if (constraints & QBluetooth::AttAccessConstraint::AttEncryptionRequired)
        return BT_GATT_PERM_READ_ENCRYPT;
    return BT_GATT_PERM_READ;
}

uint16_t writePermissions(QLowEnergyCharacteristic::PropertyTypes properties,
                          QBluetooth::AttAccessConstraints constraints)
{
    if (!(properties & (QLowEnergyCharacteristic::Write
                        | QLowEnergyCharacteristic::WriteNoResponse)))
        return 0;
    // Long writes, when Zephyr has a queue for them (CONFIG_BT_ATT_PREPARE_COUNT).
    uint16_t permissions = BT_GATT_PERM_PREPARE_WRITE;
    if (constraints & (QBluetooth::AttAccessConstraint::AttAuthenticationRequired
                       | QBluetooth::AttAccessConstraint::AttAuthorizationRequired))
        permissions |= BT_GATT_PERM_WRITE_AUTHEN;
    else if (constraints & QBluetooth::AttAccessConstraint::AttEncryptionRequired)
        permissions |= BT_GATT_PERM_WRITE_ENCRYPT;
    else
        permissions |= BT_GATT_PERM_WRITE;
    return permissions;
}

void indicationDestroyed(struct bt_gatt_indicate_params *params)
{
    delete params;
}

} // namespace

// Qt has given the service its handles (addServiceHelper()); Zephyr gives
// its attributes its own, which Qt does not see.
void QLowEnergyControllerPrivateZephyr::addToGenericAttributeList(
        const QLowEnergyServiceData &serviceData, QLowEnergyHandle startHandle)
{
    const QSharedPointer<QLowEnergyServicePrivate> qtService = localServices.value(serviceData.uuid());
    if (!qtService || qtService->startHandle != startHandle)
        return;
    if (!enable()) {
        setError(QLowEnergyController::InvalidBluetoothAdapterError);
        return;
    }

    auto *service = new LocalService;
    // Service, included services, then per characteristic its declaration,
    // value and descriptors.
    qsizetype count = 1 + serviceData.includedServices().size();
    for (const QLowEnergyCharacteristicData &c : serviceData.characteristics())
        count += 2 + c.descriptors().size();
    service->attrs.reserve(count);
    auto attribute = [service](const struct bt_uuid *uuid, uint16_t perm, auto read, auto write,
                               void *userData) {
        struct bt_gatt_attr attr{};
        attr.uuid = uuid;
        attr.read = read;
        attr.write = write;
        attr.user_data = userData;
        attr.perm = perm;
        service->attrs.push_back(attr);
        return &service->attrs.back();
    };
    auto uuid = [service](const QBluetoothUuid &u) {
        service->uuids.push_back(toZephyr(u));
        return &service->uuids.back().uuid;
    };

    attribute(serviceData.type() == QLowEnergyServiceData::ServiceTypePrimary
                      ? &primaryUuid.uuid : &secondaryUuid.uuid,
              BT_GATT_PERM_READ, bt_gatt_attr_read_service, nullptr,
              uuid(serviceData.uuid()));
    for (const QLowEnergyService *included : serviceData.includedServices()) {
        // Zephyr's include declaration points to the included service's
        // first attribute.
        const QSharedPointer<QLowEnergyServicePrivate> qtIncluded =
                localServices.value(included->serviceUuid());
        const LocalService *other = nullptr;
        for (const LocalService *s : std::as_const(gatt->zephyrServices)) {
            if (qtIncluded && s->attrOfHandle.value(qtIncluded->startHandle))
                other = s;
        }
        if (!other) {
            qCWarning(QT_BT_ZEPHYR) << "Included service" << included->serviceUuid()
                                    << "is not a local service of this controller";
            continue;
        }
        attribute(&includeUuid.uuid, BT_GATT_PERM_READ, bt_gatt_attr_read_included, nullptr,
                  const_cast<struct bt_gatt_attr *>(other->attrs.data()));
    }

    QLowEnergyHandle handle = startHandle + serviceData.includedServices().size();
    service->attrOfHandle.insert(startHandle, service->attrs.data());
    for (const QLowEnergyCharacteristicData &c : serviceData.characteristics()) {
        ++handle; // the declaration
        service->characteristics.push_back({uuid(c.uuid()), 0, uint8_t(c.properties())});
        attribute(&characteristicUuid.uuid, BT_GATT_PERM_READ, bt_gatt_attr_read_chrc, nullptr,
                  &service->characteristics.back());

        ++handle; // the value
        if (c.properties() & QLowEnergyCharacteristic::WriteSigned)
            qCWarning(QT_BT_ZEPHYR) << "Signed writes are not supported:" << c.uuid();
        service->values.push_back({gatt->peripheralId, handle, c.minimumValueLength(), c.maximumValueLength(),
                                   c.value()});
        service->attrOfHandle.insert(handle,
                attribute(uuid(c.uuid()),
                          readPermissions(c.properties(), c.readConstraints())
                                  | writePermissions(c.properties(), c.writeConstraints()),
                          readLocalAttr, writeLocalAttr, &service->values.back()));

        for (const QLowEnergyDescriptorData &d : c.descriptors()) {
            ++handle;
            if (d.uuid() == QBluetoothUuid::DescriptorType::ClientCharacteristicConfiguration) {
                // Zephyr keeps it per connection and uses it for
                // bt_gatt_notify() and bt_gatt_indicate().
                service->configurations.push_back(
                        BT_GATT_CCC_MANAGED_USER_DATA_INIT(nullptr, configurationWritten, nullptr));
                service->values.push_back({gatt->peripheralId, handle, 2, 2, d.value()});
                k_mutex_lock(&localLock, K_FOREVER);
                configurationOwners().insert(&service->configurations.back(),
                                             &service->values.back());
                k_mutex_unlock(&localLock);
                service->attrOfHandle.insert(handle,
                        attribute(&configurationUuid.uuid,
                                  BT_GATT_PERM_READ
                                          | (writePermissions(QLowEnergyCharacteristic::Write,
                                                              d.writeConstraints())
                                             & ~BT_GATT_PERM_PREPARE_WRITE),
                                  bt_gatt_attr_read_ccc, bt_gatt_attr_write_ccc,
                                  &service->configurations.back()));
                continue;
            }
            // Other descriptors: their value, as the other platforms keep it.
            const QLowEnergyCharacteristic::PropertyTypes properties =
                    (d.isReadable() ? QLowEnergyCharacteristic::Read
                                    : QLowEnergyCharacteristic::PropertyTypes())
                    | (d.isWritable() ? QLowEnergyCharacteristic::Write
                                      : QLowEnergyCharacteristic::PropertyTypes());
            service->values.push_back({gatt->peripheralId, handle, 0, BT_ATT_MAX_ATTRIBUTE_LEN, d.value()});
            service->attrOfHandle.insert(handle,
                    attribute(uuid(d.uuid()),
                              readPermissions(properties, d.readConstraints())
                                      | writePermissions(properties, d.writeConstraints()),
                              readLocalAttr, writeLocalAttr, &service->values.back()));
        }
    }

    service->service.attrs = service->attrs.data();
    service->service.attr_count = service->attrs.size();
    const int err = bt_gatt_service_register(&service->service);
    if (err) {
        qCWarning(QT_BT_ZEPHYR) << "bt_gatt_service_register() failed:" << err;
        setError(QLowEnergyController::UnknownError);
    }
    service->registered = err == 0;
    gatt->zephyrServices.append(service);
}

void QLowEnergyControllerPrivateZephyr::removeLocalServices()
{
    for (LocalService *service : std::as_const(gatt->zephyrServices)) {
        if (service->registered)
            bt_gatt_service_unregister(&service->service);
        k_mutex_lock(&localLock, K_FOREVER);
        for (const auto &config : service->configurations)
            configurationOwners().remove(&config);
        k_mutex_unlock(&localLock);
        delete service;
    }
    gatt->zephyrServices.clear();
}

namespace {

// Advertising data in Zephyr's form: entries that point into bytes.
struct ZephyrAdvertisingData
{
    QList<QByteArray> fields;
    std::vector<struct bt_data> entries;

    void add(uint8_t type, const QByteArray &bytes)
    {
        fields.append(bytes);
        entries.push_back({type, uint8_t(bytes.size()),
                           reinterpret_cast<const uint8_t *>(fields.last().constData())});
    }
};

// As the other platforms build it (qleadvertiser_bluez.cpp); rawData, when
// set, replaces the rest.
bool toZephyrAdvertisingData(const QLowEnergyAdvertisingData &data, ZephyrAdvertisingData *out)
{
    if (!data.rawData().isEmpty()) {
        const QByteArray raw = data.rawData();
        for (qsizetype i = 0; i < raw.size();) {
            const int length = uchar(raw.at(i));
            if (length == 0 || i + 1 + length > raw.size())
                return false;
            out->add(uchar(raw.at(i + 1)), raw.mid(i + 2, length - 1));
            i += 1 + length;
        }
        return true;
    }
    uint8_t flags = BT_LE_AD_NO_BREDR;
    if (data.discoverability() == QLowEnergyAdvertisingData::DiscoverabilityLimited)
        flags |= BT_LE_AD_LIMITED;
    else if (data.discoverability() == QLowEnergyAdvertisingData::DiscoverabilityGeneral)
        flags |= BT_LE_AD_GENERAL;
    out->add(BT_DATA_FLAGS, QByteArray(1, char(flags)));
    if (data.includePowerLevel())
        qCWarning(QT_BT_ZEPHYR) << "The power level in advertising data is not supported";
    if (!data.localName().isEmpty())
        out->add(BT_DATA_NAME_COMPLETE, data.localName().toUtf8());
    QByteArray uuids16, uuids32, uuids128;
    for (const QBluetoothUuid &uuid : data.services()) {
        bool ok = false;
        if (const quint16 u16 = uuid.toUInt16(&ok); ok) {
            QByteArray b(2, Qt::Uninitialized);
            qToLittleEndian(u16, b.data());
            uuids16 += b;
        } else if (const quint32 u32 = uuid.toUInt32(&ok); ok) {
            QByteArray b(4, Qt::Uninitialized);
            qToLittleEndian(u32, b.data());
            uuids32 += b;
        } else {
            const QUuid::Id128Bytes bytes = uuid.toBytes(QSysInfo::LittleEndian);
            uuids128 += QByteArray(reinterpret_cast<const char *>(bytes.data), 16);
        }
    }
    if (!uuids16.isEmpty())
        out->add(BT_DATA_UUID16_ALL, uuids16);
    if (!uuids32.isEmpty())
        out->add(BT_DATA_UUID32_ALL, uuids32);
    if (!uuids128.isEmpty())
        out->add(BT_DATA_UUID128_ALL, uuids128);
    if (data.manufacturerId() != QLowEnergyAdvertisingData::invalidManufacturerId()) {
        QByteArray b(2, Qt::Uninitialized);
        qToLittleEndian(data.manufacturerId(), b.data());
        out->add(BT_DATA_MANUFACTURER_DATA, b + data.manufacturerData());
    }
    return true;
}

} // namespace

bool QLowEnergyControllerPrivateZephyr::isAdvertising() const
{
    return gatt->advertising;
}

void QLowEnergyControllerPrivateZephyr::startAdvertising(
        const QLowEnergyAdvertisingParameters &params,
        const QLowEnergyAdvertisingData &advertisingData,
        const QLowEnergyAdvertisingData &scanResponseData)
{
    if (!enable()) {
        setError(QLowEnergyController::InvalidBluetoothAdapterError);
        return;
    }
    if (params.filterPolicy() != QLowEnergyAdvertisingParameters::IgnoreWhiteList) {
        qCWarning(QT_BT_ZEPHYR) << "Advertising filter policies are not supported";
        setError(QLowEnergyController::AdvertisingError);
        return;
    }
    ZephyrAdvertisingData ad, sd;
    if (!toZephyrAdvertisingData(advertisingData, &ad)
            || !toZephyrAdvertisingData(scanResponseData, &sd)) {
        qCWarning(QT_BT_ZEPHYR) << "Invalid raw advertising data";
        setError(QLowEnergyController::AdvertisingError);
        return;
    }
    uint32_t options = BT_LE_ADV_OPT_NONE;
    switch (params.mode()) {
    case QLowEnergyAdvertisingParameters::AdvInd:
        // Stops when a central connects (peripheralConnected()).
        options = BT_LE_ADV_OPT_CONN;
        break;
    case QLowEnergyAdvertisingParameters::AdvScanInd:
        options = BT_LE_ADV_OPT_SCANNABLE;
        break;
    case QLowEnergyAdvertisingParameters::AdvNonConnInd:
        break;
    }
    // Qt's intervals are in ms, Zephyr's in 0.625 ms.
    const struct bt_le_adv_param param = BT_LE_ADV_PARAM_INIT(
            options, uint32_t(params.minimumInterval()) * 8 / 5,
            uint32_t(params.maximumInterval()) * 8 / 5, nullptr);
    const int err = bt_le_adv_start(&param, ad.entries.data(), ad.entries.size(),
                                    sd.entries.empty() ? nullptr : sd.entries.data(),
                                    sd.entries.size());
    if (err) {
        qCWarning(QT_BT_ZEPHYR) << "bt_le_adv_start() failed:" << err;
        setError(QLowEnergyController::AdvertisingError);
        return;
    }
    gatt->advertising = true;
    setState(QLowEnergyController::AdvertisingState);
}

void QLowEnergyControllerPrivateZephyr::stopAdvertising()
{
    if (const int err = bt_le_adv_stop())
        qCWarning(QT_BT_ZEPHYR) << "bt_le_adv_stop() failed:" << err;
    gatt->advertising = false;
    setState(QLowEnergyController::UnconnectedState);
}

void QLowEnergyControllerPrivateZephyr::peripheralConnected(struct bt_conn *conn)
{
    Q_Q(QLowEnergyController);
    // Zephyr stopped advertising (BT_LE_ADV_OPT_CONN).
    gatt->advertising = false;
    gatt->conn = bt_conn_ref(conn);
    remoteDevice = fromZephyr(*bt_conn_get_dst(conn));
    setState(QLowEnergyController::ConnectedState);
    emit q->connected();
}

void QLowEnergyControllerPrivateZephyr::remoteWritten(QLowEnergyHandle handle,
                                                      const QByteArray &value)
{
    for (const auto &service : std::as_const(localServices)) {
        for (auto it = service->characteristicList.begin(); it != service->characteristicList.end();
             ++it) {
            if (it->valueHandle == handle) {
                it->value = value;
                emit service->characteristicChanged(characteristicForHandle(it.key()), value);
                return;
            }
            if (it->descriptorList.contains(handle)) {
                it->descriptorList[handle].value = value;
                emit service->descriptorWritten(descriptorForHandle(handle), value);
                return;
            }
        }
    }
}

void QLowEnergyControllerPrivateZephyr::writeLocalCharacteristic(
        const QSharedPointer<QLowEnergyServicePrivate> &service, QLowEnergyHandle charHandle,
        const QByteArray &value)
{
    QLowEnergyServicePrivate::CharData &data = service->characteristicList[charHandle];
    // As on the other platforms, a value of a wrong length is ignored.
    for (LocalService *local : std::as_const(gatt->zephyrServices)) {
        if (const struct bt_gatt_attr *attr = local->attrOfHandle.value(data.valueHandle)) {
            const auto *l = static_cast<const LocalAttr *>(attr->user_data);
            if (value.size() < l->minLength || value.size() > l->maxLength) {
                qCWarning(QT_BT_ZEPHYR) << "Ignoring a value of invalid length" << value.size()
                                        << "for characteristic" << data.uuid;
                return;
            }
        }
    }
    data.value = value;
    writeLocal(data.valueHandle, value,
               data.properties & (QLowEnergyCharacteristic::Notify
                                  | QLowEnergyCharacteristic::Indicate));
}

// A write of the application to its own service: the new value, which a
// subscribed central gets as a notification or an indication.
void QLowEnergyControllerPrivateZephyr::writeLocal(QLowEnergyHandle handle,
                                                   const QByteArray &value, bool notify)
{
    const struct bt_gatt_attr *attr = nullptr;
    for (const LocalService *service : std::as_const(gatt->zephyrServices)) {
        if ((attr = service->attrOfHandle.value(handle)))
            break;
    }
    // Zephyr keeps a client characteristic configuration, per connection.
    if (!attr || !bt_uuid_cmp(attr->uuid, &configurationUuid.uuid))
        return;
    auto *local = static_cast<LocalAttr *>(attr->user_data);
    k_mutex_lock(&localLock, K_FOREVER);
    local->value = value;
    k_mutex_unlock(&localLock);
    if (!notify || !gatt->conn)
        return;
    if (bt_gatt_is_subscribed(gatt->conn, attr, BT_GATT_CCC_NOTIFY)) {
        if (const int err = bt_gatt_notify(gatt->conn, attr, value.constData(), value.size()))
            qCWarning(QT_BT_ZEPHYR) << "bt_gatt_notify() failed:" << err;
    } else if (bt_gatt_is_subscribed(gatt->conn, attr, BT_GATT_CCC_INDICATE)) {
        auto *params = new bt_gatt_indicate_params{};
        params->attr = attr;
        params->data = value.constData();
        params->len = value.size();
        params->destroy = indicationDestroyed;
        if (const int err = bt_gatt_indicate(gatt->conn, params)) {
            qCWarning(QT_BT_ZEPHYR) << "bt_gatt_indicate() failed:" << err;
            delete params;
        }
    }
}

int QLowEnergyControllerPrivateZephyr::mtu() const
{
    return gatt->conn ? int(bt_gatt_get_mtu(gatt->conn)) : -1;
}

QT_END_NAMESPACE
