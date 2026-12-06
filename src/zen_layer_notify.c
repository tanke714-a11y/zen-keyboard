
// ZEN CheatSheet - BLE layer and key state service

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/sys/byteorder.h>

#include <zmk/keymap.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>

// ==================================================
// BLE UUIDs
// ==================================================

#define ZEN_LAYER_SERVICE_UUID \
    BT_UUID_128_ENCODE(0x7a656e01, 0x8b42, 0x4f21, \
                       0xa123, 0x0123456789ab)

#define ZEN_LAYER_STATE_UUID \
    BT_UUID_128_ENCODE(0x7a656e02, 0x8b42, 0x4f21, \
                       0xa123, 0x0123456789ab)

#define ZEN_KEY_STATE_UUID \
    BT_UUID_128_ENCODE(0x7a656e03, 0x8b42, 0x4f21, \
                       0xa123, 0x0123456789ab)

static struct bt_uuid_128 service_uuid =
    BT_UUID_INIT_128(ZEN_LAYER_SERVICE_UUID);

static struct bt_uuid_128 state_uuid =
    BT_UUID_INIT_128(ZEN_LAYER_STATE_UUID);

static struct bt_uuid_128 key_uuid =
    BT_UUID_INIT_128(ZEN_KEY_STATE_UUID);

// ==================================================
// Layer state
// ==================================================

static uint32_t get_layer_state(void)
{
    uint32_t state = zmk_keymap_layer_state();
    uint8_t base = zmk_keymap_layer_default();

    if (base < 32) {
        state |= (1UL << base);
    }

    return state;
}

static ssize_t read_layer_state(
    struct bt_conn *conn,
    const struct bt_gatt_attr *attr,
    void *buf,
    uint16_t len,
    uint16_t offset)
{
    uint8_t data[4];

    sys_put_le32(get_layer_state(), data);

    return bt_gatt_attr_read(
        conn, attr, buf, len, offset,
        data, sizeof(data));
}

// ==================================================
// Physical key state
// ==================================================

static uint64_t pressed_keys = 0;

static struct k_spinlock key_state_lock;

static uint64_t get_key_state(void)
{
    k_spinlock_key_t lock =
        k_spin_lock(&key_state_lock);

    uint64_t state = pressed_keys;

    k_spin_unlock(&key_state_lock, lock);

    return state;
}

static void update_key_state(
    uint32_t position,
    bool pressed)
{
    if (position >= 64) {
        return;
    }

    uint64_t bit = 1ULL << position;

    k_spinlock_key_t lock =
        k_spin_lock(&key_state_lock);

    if (pressed) {
        pressed_keys |= bit;
    } else {
        pressed_keys &= ~bit;
    }

    k_spin_unlock(&key_state_lock, lock);
}

static ssize_t read_key_state(
    struct bt_conn *conn,
    const struct bt_gatt_attr *attr,
    void *buf,
    uint16_t len,
    uint16_t offset)
{
    uint8_t data[8];

    sys_put_le64(get_key_state(), data);

    return bt_gatt_attr_read(
        conn, attr, buf, len, offset,
        data, sizeof(data));
}

// ==================================================
// BLE service
// ==================================================

BT_GATT_SERVICE_DEFINE(
    zen_layer_service,

    BT_GATT_PRIMARY_SERVICE(&service_uuid.uuid),

    // Existing layer characteristic
    BT_GATT_CHARACTERISTIC(
        &state_uuid.uuid,
        BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
        BT_GATT_PERM_READ_ENCRYPT,
        read_layer_state,
        NULL,
        NULL),

    BT_GATT_CCC(
        NULL,
        BT_GATT_PERM_READ_ENCRYPT |
        BT_GATT_PERM_WRITE_ENCRYPT),

    // New physical key characteristic
    BT_GATT_CHARACTERISTIC(
        &key_uuid.uuid,
        BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
        BT_GATT_PERM_READ_ENCRYPT,
        read_key_state,
        NULL,
        NULL),

    BT_GATT_CCC(
        NULL,
        BT_GATT_PERM_READ_ENCRYPT |
        BT_GATT_PERM_WRITE_ENCRYPT)
);

// ==================================================
// BLE notifications
// ==================================================

static void notify_layer_state(struct k_work *work)
{
    ARG_UNUSED(work);

    uint8_t data[4];

    sys_put_le32(get_layer_state(), data);

    bt_gatt_notify(
        NULL,
        &zen_layer_service.attrs[2],
        data,
        sizeof(data));
}

K_WORK_DEFINE(
    zen_layer_notify_work,
    notify_layer_state
);

static void notify_key_state(struct k_work *work)
{
    ARG_UNUSED(work);

    uint8_t data[8];

    sys_put_le64(get_key_state(), data);

    bt_gatt_notify(
        NULL,
        &zen_layer_service.attrs[5],
        data,
        sizeof(data));
}

K_WORK_DEFINE(
    zen_key_notify_work,
    notify_key_state
);

// ==================================================
// ZMK event listener
// ==================================================

static int zen_layer_event_listener(
    const zmk_event_t *eh)
{
    // Layer change
    if (as_zmk_layer_state_changed(eh)) {

        k_work_submit(&zen_layer_notify_work);
    }


    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(
    zen_layer_notify,
    zen_layer_event_listener
);

ZMK_SUBSCRIPTION(
    zen_layer_notify,
    zmk_layer_state_changed
);

// Capture physical key state before ZMK combo processing.

extern int __real_raise_zmk_position_state_changed(
    struct zmk_position_state_changed data
);

int __wrap_raise_zmk_position_state_changed(
    struct zmk_position_state_changed data
)
{
    update_key_state(
        data.position,
        data.state
    );

    k_work_submit(&zen_key_notify_work);

    return __real_raise_zmk_position_state_changed(data);
}
