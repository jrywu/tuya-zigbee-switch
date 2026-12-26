#include "switch_cluster.h"
#include "base_components/relay.h"
#include "cluster_common.h"
#include "consts.h"
#include "device_config/nvm_items.h"
#include "hal/nvm.h"

#include "hal/printf_selector.h"
#include "hal/system.h"
#include "hal/tasks.h"
#include "hal/timer.h"
#include "poll_control_cluster.h"
#include "relay_cluster.h"
#include "zigbee_commands.h"

const uint8_t  multistate_out_of_service     = 0;
const uint8_t  multistate_flags              = 0;
const uint16_t multistate_num_of_states      = 3;
const uint8_t  long_cluster_binded_mode_long = ZCL_ONOFF_CONFIGURATION_BINDED_MODE_LONG;

#define MULTISTATE_NOT_PRESSED     0
#define MULTISTATE_PRESS           1
#define MULTISTATE_LONG_PRESS      2
#define MULTISTATE_POSITION_ON     3
#define MULTISTATE_POSITION_OFF    4
#define MULTISTATE_DOUBLE_PRESS    7
#define MULTISTATE_TRIPLE_PRESS    10

// Multi press: with a window > 0, short presses are counted until no other
// press follows in the window after a release. One press does the normal
// action. Two or three presses only send a report. More presses do nothing.
#define DOUBLE_PRESS_WINDOW_MAX_MS        1000
// Battery switches have it on by default. Other devices act immediately.
#ifdef END_DEVICE
#define DOUBLE_PRESS_WINDOW_DEFAULT_MS    300
#else
#define DOUBLE_PRESS_WINDOW_DEFAULT_MS    0
#endif

extern zigbee_relay_cluster relay_clusters[];
extern uint8_t relay_clusters_cnt;
extern zigbee_switch_cluster switch_clusters[];
extern uint8_t switch_clusters_cnt;
extern zigbee_switch_long_cluster switch_long_clusters[];
extern uint8_t switch_long_clusters_cnt;

void switch_cluster_on_button_press(zigbee_switch_cluster *cluster);
void switch_cluster_on_button_release(zigbee_switch_cluster *cluster);
void switch_cluster_on_button_long_press(zigbee_switch_cluster *cluster);
static void switch_cluster_finish_short_presses(void *arg);
static void group_toggle_prepare(uint8_t endpoint);
static void switch_cluster_load_double_press_window(
    zigbee_switch_cluster *cluster);

zigbee_switch_cluster *     switch_cluster_by_endpoint[16];
zigbee_switch_long_cluster *switch_long_cluster_by_endpoint[16];

// Returns the long_press_ep paired with this switch_ep, or NULL if switch_ep
// is in deprecated LONG mode (which mutes long_press_ep entirely).
static zigbee_switch_long_cluster *get_long_press_cluster(
    const zigbee_switch_cluster *cluster) {
    if (cluster->switch_idx < switch_long_clusters_cnt &&
        cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_LONG &&
        cluster->binded_mode != ZCL_ONOFF_CONFIGURATION_BINDED_MODE_LONG) {
        return &switch_long_clusters[cluster->switch_idx];
    }
    return NULL;
}

static bool relay_index_is_valid(uint8_t relay_index) {
    return relay_index > 0 && relay_index <= relay_clusters_cnt;
}

static void sync_switch_indicator_led(zigbee_switch_cluster *cluster) {
    if (cluster->indicator_led == NULL) {
        return;
    }

    if (cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED &&
        relay_index_is_valid(cluster->relay_index)) {
        return;
    }

    led_off(cluster->indicator_led);
}

void update_switch_clusters() {
    for (int i = 0; i < switch_clusters_cnt; i++) {
        sync_switch_indicator_led(&switch_clusters[i]);
    }
}

static void switch_cluster_flash_indicator(zigbee_switch_cluster *cluster) {
    if (cluster->indicator_led == NULL) {
        return;
    }
    // Skip flash when relay is attached — the relay toggle itself changes the
    // indicator, and the blink would race with sync_indicator_led.
    if (cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED &&
        relay_index_is_valid(cluster->relay_index)) {
        return;
    }
    // Only flash when LED is idle (not in "not connected" forever-blink)
    if (cluster->indicator_led->blink_times_left == 0) {
        led_blink(cluster->indicator_led, 50, 50, 1);
    }
}

void switch_cluster_store_attrs_to_nv(zigbee_switch_cluster *cluster);
void switch_cluster_load_attrs_from_nv(zigbee_switch_cluster *cluster);
void switch_cluster_on_write_attr(zigbee_switch_cluster *cluster,
                                  uint16_t attribute_id);
void switch_long_cluster_store_attrs_to_nv(zigbee_switch_long_cluster *cluster);
void switch_long_cluster_load_attrs_from_nv(zigbee_switch_long_cluster *cluster);
void switch_long_cluster_on_write_attr(zigbee_switch_long_cluster *cluster,
                                       uint16_t attribute_id);

void switch_cluster_report_action(zigbee_switch_cluster *cluster);

void switch_cluster_callback_attr_write_trampoline(uint8_t endpoint,
                                                   uint16_t attribute_id) {
    if (switch_cluster_by_endpoint[endpoint] != NULL) {
        switch_cluster_on_write_attr(switch_cluster_by_endpoint[endpoint],
                                     attribute_id);
    } else if (switch_long_cluster_by_endpoint[endpoint] != NULL) {
        switch_long_cluster_on_write_attr(
            switch_long_cluster_by_endpoint[endpoint],
            attribute_id);
    }
}

void switch_cluster_add_to_endpoint(zigbee_switch_cluster *cluster,
                                    hal_zigbee_endpoint *endpoint) {
    switch_cluster_by_endpoint[endpoint->endpoint] = cluster;
    cluster->endpoint = endpoint->endpoint;
    switch_cluster_load_attrs_from_nv(cluster);

    cluster->button->on_press =
        (ev_button_callback_t)switch_cluster_on_button_press;
    cluster->button->on_release =
        (ev_button_callback_t)switch_cluster_on_button_release;
    cluster->button->on_long_press =
        (ev_button_callback_t)switch_cluster_on_button_long_press;
    cluster->button->callback_param = cluster;

    switch_cluster_load_double_press_window(cluster);
    cluster->short_press_cnt          = 0;
    cluster->short_press_task.handler = switch_cluster_finish_short_presses;
    cluster->short_press_task.arg     = cluster;
    hal_tasks_init(&cluster->short_press_task);
    if (cluster->action == ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP) {
        group_toggle_prepare(cluster->endpoint);
    }

    SETUP_ATTR(0, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_TYPE, ZCL_DATA_TYPE_ENUM8,
               ATTR_READONLY, cluster->mode);
    SETUP_ATTR(1, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_ACTIONS,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE, cluster->action);
    SETUP_ATTR(2, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_MODE, ZCL_DATA_TYPE_ENUM8,
               ATTR_WRITABLE, cluster->mode);
    SETUP_ATTR(3, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_MODE,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE, cluster->relay_mode);
    SETUP_ATTR(4, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_INDEX,
               ZCL_DATA_TYPE_UINT8, ATTR_WRITABLE, cluster->relay_index);
    SETUP_ATTR(5, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_LONG_PRESS_DUR,
               ZCL_DATA_TYPE_UINT16, ATTR_WRITABLE,
               cluster->button->long_press_duration_ms);
    SETUP_ATTR(6, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_LEVEL_MOVE_RATE,
               ZCL_DATA_TYPE_UINT8, ATTR_WRITABLE, cluster->level_move_rate);
    SETUP_ATTR(7, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_BINDING_MODE,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE, cluster->binded_mode);
    SETUP_ATTR(8, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_DOUBLE_PRESS_WINDOW,
               ZCL_DATA_TYPE_UINT16, ATTR_WRITABLE,
               cluster->double_press_window_ms);

    // Configuration
    endpoint->clusters[endpoint->cluster_count].cluster_id =
        ZCL_CLUSTER_ON_OFF_SWITCH_CONFIG;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 9;
    endpoint->clusters[endpoint->cluster_count].attributes      = cluster->attr_infos;
    endpoint->clusters[endpoint->cluster_count].is_server       = 1;
    endpoint->cluster_count++;

    // Output ON OFF to bind to other devices
    endpoint->clusters[endpoint->cluster_count].cluster_id      = ZCL_CLUSTER_ON_OFF;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 0;
    endpoint->clusters[endpoint->cluster_count].attributes      = NULL;
    endpoint->clusters[endpoint->cluster_count].is_server       = 0;
    endpoint->cluster_count++;

    SETUP_ATTR_FOR_TABLE(cluster->multistate_attr_infos, 0,
                         ZCL_ATTR_MULTISTATE_INPUT_NUMBER_OF_STATES,
                         ZCL_DATA_TYPE_UINT16, ATTR_READONLY,
                         multistate_num_of_states);
    SETUP_ATTR_FOR_TABLE(cluster->multistate_attr_infos, 1,
                         ZCL_ATTR_MULTISTATE_INPUT_OUT_OF_SERVICE,
                         ZCL_DATA_TYPE_BOOLEAN, ATTR_READONLY,
                         multistate_out_of_service);
    SETUP_ATTR_FOR_TABLE(cluster->multistate_attr_infos, 2,
                         ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE,
                         ZCL_DATA_TYPE_UINT16, ATTR_READONLY,
                         cluster->multistate_state);
    SETUP_ATTR_FOR_TABLE(cluster->multistate_attr_infos, 3,
                         ZCL_ATTR_MULTISTATE_INPUT_STATUS_FLAGS,
                         ZCL_DATA_TYPE_BITMAP8, ATTR_READONLY, multistate_flags);

    // Output
    endpoint->clusters[endpoint->cluster_count].cluster_id =
        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 4;
    endpoint->clusters[endpoint->cluster_count].attributes      =
        cluster->multistate_attr_infos;
    endpoint->clusters[endpoint->cluster_count].is_server = 1;
    endpoint->cluster_count++;

    // Output Level for other devices
    endpoint->clusters[endpoint->cluster_count].cluster_id =
        ZCL_CLUSTER_LEVEL_CONTROL;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 0;
    endpoint->clusters[endpoint->cluster_count].attributes      = NULL;
    endpoint->clusters[endpoint->cluster_count].is_server       = 0;
    endpoint->cluster_count++;
}

// Perform the relay action for ON position (position 1 in ZCL docs)
void switch_cluster_relay_action_on(zigbee_switch_cluster *cluster) {
    if (!relay_index_is_valid(cluster->relay_index))
        return;

    zigbee_relay_cluster *relay_cluster =
        &relay_clusters[cluster->relay_index - 1];

    switch (cluster->action) {
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_ONOFF:
        relay_cluster_on(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_OFFON:
        relay_cluster_off(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SIMPLE:
        relay_cluster_toggle(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_SYNC:
        relay_cluster_toggle(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_OPPOSITE:
        relay_cluster_toggle(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP:
        relay_cluster_toggle(relay_cluster);
        break;
    }
}

// Perform the relay action for OFF position (position 2 in ZCL docs)
void switch_cluster_relay_action_off(zigbee_switch_cluster *cluster) {
    if (!relay_index_is_valid(cluster->relay_index))
        return;

    zigbee_relay_cluster *relay_cluster =
        &relay_clusters[cluster->relay_index - 1];

    switch (cluster->action) {
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_ONOFF:
        relay_cluster_off(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_OFFON:
        relay_cluster_on(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SIMPLE:
        relay_cluster_toggle(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_SYNC:
        relay_cluster_toggle(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_OPPOSITE:
        relay_cluster_toggle(relay_cluster);
        break;
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP:
        relay_cluster_toggle(relay_cluster);
        break;
    }
}

static void send_onoff_cmd_to_bindings(uint8_t endpoint, uint8_t cmd_id) {
    hal_zigbee_cmd c = build_onoff_cmd(endpoint, cmd_id);

    hal_zigbee_send_cmd_to_bindings(&c);
}

// Group toggle: read the state of all bound lights, then send one common
// command. If at least one light is on, all go off. If all are off, all go on.
// Without an answer, a plain Toggle is sent.
//
// Group messages can get lost, and routers forward only about 9 of them in 9
// seconds. Therefore the switch learns the addresses of the lights with one
// group question in the background. After that it asks each light directly. It
// sends the command to the group, so that all lights change together, and then
// again to each light, in case the group message was lost.

// A battery device gets the answers only when it polls its parent. Do not poll
// much faster: after 3 failed polls in a row the Silabs SDK starts a search for
// a new parent. The SDK itself repeats a failed poll after 100 ms.
#define GROUP_TOGGLE_POLL_MS              60
#define GROUP_TOGGLE_SLOW_POLL_MS         200
// Time to wait for the answers before the command is sent
#define GROUP_TOGGLE_TIMEOUT_MS           500
// Unknown lights: time without a new answer after which the switch decides
#define GROUP_TOGGLE_QUIET_MS             200
// The lights can report the old state for some time after a command (fade).
// During this time, use the last command instead of a question.
#define GROUP_TOGGLE_RECENT_MS            1000
// Delay between the group command and the direct commands
#define GROUP_TOGGLE_DIRECT_DELAY_MS      80
#define GROUP_TOGGLE_DIRECT_LEARN_MS      400
#define GROUP_TOGGLE_LEARN_TIME_MS        2000
#define GROUP_TOGGLE_LEARN_INTERVAL_MS    (10 * 60 * 1000)
#define GROUP_TOGGLE_LEARN_DELAY_MS       2000
#define GROUP_TOGGLE_LEARN_RETRY_MS       5000
#define GROUP_TOGGLE_LEARN_MAX_TRIES      3
#define GROUP_TOGGLE_MAX_DEVICES          8
// Forget a light that did not answer this number of direct questions in a row
#define GROUP_TOGGLE_MAX_MISSES           3
// Forget a light that did not answer this number of group questions in a row.
// It was probably removed from the group.
#define GROUP_TOGGLE_MAX_UNSEEN           2
// Number of buttons with this action that keep their list of lights
#define GROUP_TOGGLE_MAX_LISTS            4
#define GROUP_TOGGLE_NO_CMD               0xFF

typedef struct {
    uint8_t         endpoint;    // 0 = free
    uint8_t         count;
    bool            incomplete;  // More lights than GROUP_TOGGLE_MAX_DEVICES
    bool            learned;     // One group question got all its time
    bool            learn_again;
    uint8_t         learn_tries;
    uint8_t         presses;     // Presses without a command until now
    uint8_t         recent_cmd;
    uint32_t        recent_ms;
    uint32_t        learned_ms;
    hal_zigbee_node nodes[GROUP_TOGGLE_MAX_DEVICES];
    uint8_t         misses[GROUP_TOGGLE_MAX_DEVICES];
    uint8_t         unseen[GROUP_TOGGLE_MAX_DEVICES];
} group_toggle_list;

typedef enum {
    GROUP_TOGGLE_IDLE = 0,
    GROUP_TOGGLE_ASK,        // A press waits for the answers
    GROUP_TOGGLE_LEARN_WAIT, // Learning starts soon
    GROUP_TOGGLE_LEARN,      // Collect the answers to a group question
} group_toggle_phase;

static group_toggle_list group_toggle_lists[GROUP_TOGGLE_MAX_LISTS];

static struct {
    bool               initialized;
    group_toggle_phase phase;
    group_toggle_list *list;
    bool               answered;
    uint8_t            expected_mask; // Known lights that must answer
    uint8_t            answered_mask;
    uint32_t           started_ms;
    uint32_t           last_answer_ms;
    hal_task_t         task;
    // Direct commands that follow the group command
    group_toggle_list *direct_list; // NULL = nothing to send
    uint8_t            direct_cmd;
    hal_task_t         direct_task;
} group_toggle;

static void group_toggle_next(void);

static bool group_toggle_list_is_busy(const group_toggle_list *list) {
    return list->presses > 0 || list == group_toggle.direct_list ||
           (list == group_toggle.list &&
            group_toggle.phase != GROUP_TOGGLE_IDLE);
}

// Returns NULL if all lists are in use
static group_toggle_list *group_toggle_get_list(uint8_t endpoint,
                                                bool replace_other) {
    group_toggle_list *list = NULL;

    for (int i = 0; i < GROUP_TOGGLE_MAX_LISTS; i++) {
        if (group_toggle_lists[i].endpoint == endpoint) {
            return &group_toggle_lists[i];
        }
        if (list == NULL && group_toggle_lists[i].endpoint == 0) {
            list = &group_toggle_lists[i];
        }
    }
    for (int i = 0; list == NULL && replace_other && i < GROUP_TOGGLE_MAX_LISTS;
         i++) {
        if (!group_toggle_list_is_busy(&group_toggle_lists[i])) {
            list = &group_toggle_lists[i];
        }
    }
    if (list != NULL) {
        list->endpoint    = endpoint;
        list->count       = 0;
        list->incomplete  = false;
        list->learned     = false;
        list->learn_again = false;
        list->learn_tries = 0;
        list->presses     = 0;
        list->recent_cmd  = GROUP_TOGGLE_NO_CMD;
    }
    return list;
}

static bool group_toggle_same_node(hal_zigbee_node a, hal_zigbee_node b) {
    return a.short_addr == b.short_addr && a.endpoint == b.endpoint;
}

static bool group_toggle_same_lights(const group_toggle_list *a,
                                     const group_toggle_list *b) {
    if (a == b) {
        return true;
    }
    if (a->count == 0 || a->count != b->count || a->incomplete ||
        b->incomplete) {
        return false;
    }
    for (int i = 0; i < a->count; i++) {
        bool found = false;
        for (int j = 0; j < b->count && !found; j++) {
            found = group_toggle_same_node(a->nodes[i], b->nodes[j]);
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// Returns the bit of the light, or 0 if the list is full
static uint8_t group_toggle_add_device(group_toggle_list *list,
                                       hal_zigbee_node node) {
    for (int i = 0; i < list->count; i++) {
        if (group_toggle_same_node(list->nodes[i], node)) {
            return 1 << i;
        }
    }
    if (list->count >= GROUP_TOGGLE_MAX_DEVICES) {
        list->incomplete = true;
        return 0;
    }
    list->nodes[list->count]  = node;
    list->misses[list->count] = 0;
    list->unseen[list->count] = 0;
    return 1 << list->count++;
}

// Count the lights in silent_mask in the given counters (misses or unseen) and
// remove a light at the limit. Returns true if a light was removed.
static bool group_toggle_drop_silent(group_toggle_list *list, uint8_t *counters,
                                     uint8_t silent_mask, uint8_t limit) {
    uint8_t kept = 0;

    for (int i = 0; i < list->count; i++) {
        counters[i] = (silent_mask & (1 << i)) ? counters[i] + 1 : 0;
        if (counters[i] >= limit) {
            continue;
        }
        list->nodes[kept]  = list->nodes[i];
        list->misses[kept] = list->misses[i];
        list->unseen[kept] = list->unseen[i];
        kept++;
    }
    bool removed = kept != list->count;
    list->count = kept;
    return removed;
}

static void group_toggle_send_direct(void) {
    group_toggle_list *list = group_toggle.direct_list;

    if (list == NULL) {
        return;
    }
    hal_tasks_unschedule(&group_toggle.direct_task);
    group_toggle.direct_list = NULL;
    if (list->count > 0) {
        hal_zigbee_cmd c = build_onoff_cmd(list->endpoint,
                                           group_toggle.direct_cmd);
        hal_zigbee_send_cmd_to_nodes(&c, list->nodes, list->count);
    }
}

static void group_toggle_direct_handler(void *arg) {
    (void)arg;
    group_toggle_send_direct();
}

static uint8_t group_toggle_opposite(uint8_t cmd_id) {
    return cmd_id == ZCL_CMD_ONOFF_ON ? ZCL_CMD_ONOFF_OFF : ZCL_CMD_ONOFF_ON;
}

// Send the command for all presses that wait. cmd_id is the correct command for
// one press. A second press in the meantime reverses it, a third one restores
// it, and so on.
static void group_toggle_send(group_toggle_list *list, uint8_t cmd_id,
                              uint32_t direct_delay_ms) {
    bool even = (list->presses & 1) == 0;

    list->presses = 0;
    if (cmd_id == ZCL_CMD_ONOFF_TOGGLE) {
        list->recent_cmd = GROUP_TOGGLE_NO_CMD;
        group_toggle_send_direct();
        if (!even) {
            send_onoff_cmd_to_bindings(list->endpoint, cmd_id);
        }
        return;
    }
    if (even) {
        cmd_id = group_toggle_opposite(cmd_id);
    }

    // Older direct commands to the same lights are not valid any more
    if (group_toggle.direct_list != NULL &&
        group_toggle_same_lights(group_toggle.direct_list, list)) {
        hal_tasks_unschedule(&group_toggle.direct_task);
        group_toggle.direct_list = NULL;
    }
    group_toggle_send_direct();

    send_onoff_cmd_to_bindings(list->endpoint, cmd_id);
    list->recent_cmd         = cmd_id;
    list->recent_ms          = hal_millis();
    group_toggle.direct_list = list;
    group_toggle.direct_cmd  = cmd_id;
    hal_tasks_schedule(&group_toggle.direct_task, direct_delay_ms);
}

// Returns the last command to the same lights if it is recent
static uint8_t group_toggle_recent_cmd(const group_toggle_list *list) {
    uint32_t now    = hal_millis();
    uint32_t age    = GROUP_TOGGLE_RECENT_MS;
    uint8_t  cmd_id = GROUP_TOGGLE_NO_CMD;

    for (int i = 0; i < GROUP_TOGGLE_MAX_LISTS; i++) {
        const group_toggle_list *other = &group_toggle_lists[i];
        if (other->endpoint != 0 && other->recent_cmd != GROUP_TOGGLE_NO_CMD &&
            now - other->recent_ms < age &&
            group_toggle_same_lights(other, list)) {
            age    = now - other->recent_ms;
            cmd_id = other->recent_cmd;
        }
    }
    return cmd_id;
}

// A hold changes the lights in another way: do not use the last command
static void group_toggle_forget_recent(void) {
    group_toggle_send_direct();
    for (int i = 0; i < GROUP_TOGGLE_MAX_LISTS; i++) {
        group_toggle_lists[i].recent_cmd = GROUP_TOGGLE_NO_CMD;
    }
}

static void group_toggle_begin(group_toggle_phase phase, group_toggle_list *list,
                               uint8_t expected_mask) {
    group_toggle.phase         = phase;
    group_toggle.list          = list;
    group_toggle.answered      = false;
    group_toggle.expected_mask = expected_mask;
    group_toggle.answered_mask = 0;
    group_toggle.started_ms    = hal_millis();
    hal_tasks_schedule(&group_toggle.task, GROUP_TOGGLE_POLL_MS);
}

// Returns false if the press is already complete
static bool group_toggle_start_press(group_toggle_list *list) {
    uint8_t recent_cmd = group_toggle_recent_cmd(list);

    if (recent_cmd != GROUP_TOGGLE_NO_CMD) {
        group_toggle_send(list, group_toggle_opposite(recent_cmd),
                          GROUP_TOGGLE_DIRECT_DELAY_MS);
        return false;
    }

    bool                direct        = list->learned && !list->incomplete && list->count > 0;
    uint8_t             expected_mask = 0;
    hal_zigbee_status_t status;
    if (direct) {
        expected_mask = (uint8_t)((1u << list->count) - 1);
        status        = hal_zigbee_read_attr_from_nodes(
            list->endpoint, ZCL_CLUSTER_ON_OFF, ZCL_ATTR_ONOFF, list->nodes,
            list->count);
    } else {
        status = hal_zigbee_read_attr_from_bindings(
            list->endpoint, ZCL_CLUSTER_ON_OFF, ZCL_ATTR_ONOFF);
    }
    if (status != HAL_ZIGBEE_OK) {
        group_toggle_send(list, ZCL_CMD_ONOFF_TOGGLE, 0);
        return false;
    }
    group_toggle_begin(GROUP_TOGGLE_ASK, list, expected_mask);
    return true;
}

static void group_toggle_schedule_learning(void) {
    uint32_t now = hal_millis();

    for (int i = 0; i < GROUP_TOGGLE_MAX_LISTS; i++) {
        group_toggle_list *list = &group_toggle_lists[i];
        if (list->endpoint == 0 || list->incomplete ||
            list->learn_tries >= GROUP_TOGGLE_LEARN_MAX_TRIES) {
            continue;
        }
        if (!list->learned || list->learn_again ||
            now - list->learned_ms >= GROUP_TOGGLE_LEARN_INTERVAL_MS) {
            group_toggle.phase = GROUP_TOGGLE_LEARN_WAIT;
            group_toggle.list  = list;
            hal_tasks_schedule(&group_toggle.task,
                               list->learn_tries == 0
                                 ? GROUP_TOGGLE_LEARN_DELAY_MS
                                 : GROUP_TOGGLE_LEARN_RETRY_MS);
            return;
        }
    }
}

// Handle the presses that wait. After that, learn in the background.
static void group_toggle_next(void) {
    hal_tasks_unschedule(&group_toggle.task);
    group_toggle.phase = GROUP_TOGGLE_IDLE;
    for (int i = 0; i < GROUP_TOGGLE_MAX_LISTS; i++) {
        if (group_toggle_lists[i].presses > 0 &&
            group_toggle_start_press(&group_toggle_lists[i])) {
            return;
        }
    }
    group_toggle_schedule_learning();
}

static void group_toggle_finish_ask(uint8_t cmd_id) {
    group_toggle_list *list = group_toggle.list;
    bool group_question     = group_toggle.expected_mask == 0;

    group_toggle.phase = GROUP_TOGGLE_IDLE;
    group_toggle_send(list, cmd_id, group_question ? GROUP_TOGGLE_DIRECT_LEARN_MS
                                                   : GROUP_TOGGLE_DIRECT_DELAY_MS);
    if (group_question && !list->incomplete) {
        // More lights can still answer. Collect these answers too.
        group_toggle.phase = GROUP_TOGGLE_LEARN;
        hal_tasks_schedule(&group_toggle.task, GROUP_TOGGLE_POLL_MS);
        for (int i = 0; i < GROUP_TOGGLE_MAX_LISTS; i++) {
            if (group_toggle_lists[i].presses > 0) {
                group_toggle_next();
                return;
            }
        }
        return;
    }
    group_toggle_next();
}

// An answer with state On ends the question at once. Therefore all answers up
// to now were Off, or there was no answer.
static void group_toggle_finish_without_on(void) {
    group_toggle_list *list = group_toggle.list;

    if (!group_toggle.answered) {
        list->count   = 0;
        list->learned = false;
        group_toggle_finish_ask(ZCL_CMD_ONOFF_TOGGLE);
        return;
    }
    if (group_toggle.expected_mask != 0 &&
        group_toggle_drop_silent(list, list->misses,
                                 group_toggle.expected_mask &
                                 ~group_toggle.answered_mask,
                                 GROUP_TOGGLE_MAX_MISSES)) {
        list->learn_again = true;
    }
    group_toggle_finish_ask(ZCL_CMD_ONOFF_ON);
}

static void group_toggle_finish_learning(void) {
    group_toggle_list *list = group_toggle.list;

    if (group_toggle.answered) {
        uint8_t known_mask = (uint8_t)((1u << list->count) - 1);
        group_toggle_drop_silent(list, list->unseen,
                                 known_mask & ~group_toggle.answered_mask,
                                 GROUP_TOGGLE_MAX_UNSEEN);
        list->learned     = true;
        list->learn_again = false;
        list->learned_ms  = hal_millis();
        list->learn_tries = 0;
    } else {
        list->learn_tries++;
    }
    group_toggle_next();
}

static void group_toggle_on_answer(uint8_t endpoint, uint16_t cluster_id,
                                   hal_zigbee_node source,
                                   const uint8_t *payload,
                                   uint16_t payload_len) {
    if ((group_toggle.phase != GROUP_TOGGLE_ASK &&
         group_toggle.phase != GROUP_TOGGLE_LEARN) ||
        endpoint != group_toggle.list->endpoint ||
        cluster_id != ZCL_CLUSTER_ON_OFF) {
        return;
    }
    // More answers can wait at the parent, which gives one message per poll.
    hal_zigbee_request_pending_data();

    // Record: attribute ID (2 bytes), status, data type, value.
    // The coordinator can be bound too. It answers with an error status.
    if (payload_len < 5 || payload[0] != (ZCL_ATTR_ONOFF & 0xFF) ||
        payload[1] != (ZCL_ATTR_ONOFF >> 8) || payload[2] != 0 ||
        payload[3] != ZCL_DATA_TYPE_BOOLEAN) {
        return;
    }

    group_toggle.answered       = true;
    group_toggle.answered_mask |=
        group_toggle_add_device(group_toggle.list, source);
    group_toggle.last_answer_ms = hal_millis();
    if (group_toggle.phase == GROUP_TOGGLE_LEARN) {
        return;
    }
    if (payload[4] == 1) {
        group_toggle_finish_ask(ZCL_CMD_ONOFF_OFF);
        return;
    }
    // All known lights are off: no need to wait
    if (group_toggle.expected_mask != 0 &&
        (group_toggle.expected_mask & ~group_toggle.answered_mask) == 0) {
        group_toggle_finish_without_on();
    }
}

static void group_toggle_handler(void *arg) {
    (void)arg;
    uint32_t now     = hal_millis();
    uint32_t elapsed = now - group_toggle.started_ms;

    switch (group_toggle.phase) {
    case GROUP_TOGGLE_ASK:
        if (elapsed >= GROUP_TOGGLE_TIMEOUT_MS ||
            (group_toggle.expected_mask == 0 && group_toggle.answered &&
             now - group_toggle.last_answer_ms >= GROUP_TOGGLE_QUIET_MS)) {
            group_toggle_finish_without_on();
            return;
        }
        break;

    case GROUP_TOGGLE_LEARN_WAIT:
        if (hal_zigbee_read_attr_from_bindings(
                group_toggle.list->endpoint, ZCL_CLUSTER_ON_OFF,
                ZCL_ATTR_ONOFF) != HAL_ZIGBEE_OK) {
            group_toggle.list->learn_tries++;
            group_toggle_next();
            return;
        }
        group_toggle_begin(GROUP_TOGGLE_LEARN, group_toggle.list, 0);
        return;

    case GROUP_TOGGLE_LEARN:
        if (elapsed >= GROUP_TOGGLE_LEARN_TIME_MS) {
            group_toggle_finish_learning();
            return;
        }
        break;

    default:
        return;
    }

    hal_zigbee_request_pending_data();
    hal_tasks_schedule(&group_toggle.task, elapsed < GROUP_TOGGLE_TIMEOUT_MS
                                             ? GROUP_TOGGLE_POLL_MS
                                             : GROUP_TOGGLE_SLOW_POLL_MS);
}

static void group_toggle_init(void) {
    if (!group_toggle.initialized) {
        group_toggle.task.handler = group_toggle_handler;
        group_toggle.task.arg     = NULL;
        hal_tasks_init(&group_toggle.task);
        group_toggle.direct_task.handler = group_toggle_direct_handler;
        group_toggle.direct_task.arg     = NULL;
        hal_tasks_init(&group_toggle.direct_task);
        hal_zigbee_register_on_read_attr_rsp_callback(group_toggle_on_answer);
        group_toggle.initialized = true;
    }
}

static void group_toggle_press(uint8_t endpoint) {
    group_toggle_init();

    group_toggle_list *list = group_toggle_get_list(endpoint, true);
    if (list == NULL) {
        send_onoff_cmd_to_bindings(endpoint, ZCL_CMD_ONOFF_TOGGLE);
        return;
    }
    list->presses++;
    list->learn_tries = 0;
    // A press during a question is included when the question ends
    if (group_toggle.phase != GROUP_TOGGLE_ASK) {
        group_toggle_next();
    }
}

// Learn the lights before the first press: after a start and after the user
// selects this action
static void group_toggle_prepare(uint8_t endpoint) {
    group_toggle_init();

    group_toggle_list *list = group_toggle_get_list(endpoint, false);
    if (list == NULL) {
        return;
    }
    list->learn_again = true;
    list->learn_tries = 0;
    if (group_toggle.phase == GROUP_TOGGLE_IDLE) {
        group_toggle_schedule_learning();
    }
}

void send_onoff_action_to_bindings(uint8_t endpoint, uint8_t action,
                                   uint8_t relay_index) {
    if (hal_zigbee_get_network_status() != HAL_ZIGBEE_NETWORK_JOINED) {
        return;
    }

    uint8_t cmd_id;

    switch (action) {
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_ONOFF:
        cmd_id = ZCL_CMD_ONOFF_ON;
        break;

    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_OFFON:
        cmd_id = ZCL_CMD_ONOFF_OFF;
        break;

    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SIMPLE:
        cmd_id = ZCL_CMD_ONOFF_TOGGLE;
        break;

    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_SYNC:
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_OPPOSITE:
        if (!relay_index_is_valid(relay_index)) {
            cmd_id = ZCL_CMD_ONOFF_TOGGLE;
        } else {
            zigbee_relay_cluster *relay_cluster = &relay_clusters[relay_index - 1];
            if (action == ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SMART_SYNC)
                cmd_id = (relay_cluster->relay->on) ? ZCL_CMD_ONOFF_ON
                                                    : ZCL_CMD_ONOFF_OFF;
            else
                cmd_id = (relay_cluster->relay->on) ? ZCL_CMD_ONOFF_OFF
                                                    : ZCL_CMD_ONOFF_ON;
        }
        break;

    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP:
        group_toggle_press(endpoint);
        return;

    default:
        return;
    }

    send_onoff_cmd_to_bindings(endpoint, cmd_id);
}

// Send OnOff command to binded device based on ON position (position 1 in
// ZCL docs)
void switch_cluster_binding_action_on(zigbee_switch_cluster *cluster) {
    send_onoff_action_to_bindings(cluster->endpoint, cluster->action,
                                  cluster->relay_index);
}

// Send OnOff command to binded device based on OFF position (position 2 in
// ZCL docs)
void switch_cluster_binding_action_off(zigbee_switch_cluster *cluster) {
    uint8_t action = cluster->action;

    switch (action) {
    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_ONOFF:
        action = ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_OFFON;
        break;

    case ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_OFFON:
        action = ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_ONOFF;
        break;
    }

    send_onoff_action_to_bindings(cluster->endpoint, action,
                                  cluster->relay_index);
}

void switch_cluster_level_stop(zigbee_switch_cluster *cluster,
                               zigbee_switch_long_cluster *long_cluster) {
    if (hal_zigbee_get_network_status() != HAL_ZIGBEE_NETWORK_JOINED) {
        return;
    }

    hal_zigbee_cmd c = build_level_stop_cmd(cluster->endpoint,
                                            ZCL_CMD_LEVEL_STOP_WITH_ON_OFF);
    hal_zigbee_send_cmd_to_bindings(&c);

    if (long_cluster != NULL) {
        uint8_t stop_cmd =
            (long_cluster->move_command == ZCL_CMD_LEVEL_MOVE_WITH_ON_OFF)
                ? ZCL_CMD_LEVEL_STOP_WITH_ON_OFF
                : ZCL_CMD_LEVEL_STOP;
        hal_zigbee_cmd long_c = build_level_stop_cmd(long_cluster->endpoint,
                                                     stop_cmd);
        hal_zigbee_send_cmd_to_bindings(&long_c);
    }
}

void switch_cluster_level_control(zigbee_switch_cluster *cluster,
                                  zigbee_switch_long_cluster *long_cluster) {
    if (hal_zigbee_get_network_status() != HAL_ZIGBEE_NETWORK_JOINED) {
        return;
    }

    group_toggle_forget_recent();

    hal_zigbee_cmd c = build_level_move_cmd(cluster->endpoint,
                                            ZCL_CMD_LEVEL_MOVE_WITH_ON_OFF,
                                            cluster->level_move_direction,
                                            cluster->level_move_rate);
    hal_zigbee_send_cmd_to_bindings(&c);

    if (long_cluster != NULL) {
        uint8_t direction =
            (long_cluster->level_move_direction == ZCL_LEVEL_MOVE_DIRECTION_ALTERNATE)
                ? cluster->level_move_direction
                : long_cluster->level_move_direction;
        hal_zigbee_cmd long_c = build_level_move_cmd(long_cluster->endpoint,
                                                     long_cluster->move_command,
                                                     direction,
                                                     long_cluster->level_move_rate);
        hal_zigbee_send_cmd_to_bindings(&long_c);
    }

    if (cluster->level_move_direction == ZCL_LEVEL_MOVE_DOWN) {
        cluster->level_move_direction = ZCL_LEVEL_MOVE_UP;
    } else {
        cluster->level_move_direction = ZCL_LEVEL_MOVE_DOWN;
    }
}

static void switch_cluster_short_press_action(zigbee_switch_cluster *cluster) {
    if (cluster->relay_mode == ZCL_ONOFF_CONFIGURATION_RELAY_MODE_SHORT) {
        switch_cluster_relay_action_on(cluster);
    }
    if (cluster->binded_mode == ZCL_ONOFF_CONFIGURATION_BINDED_MODE_SHORT) {
        send_onoff_action_to_bindings(cluster->endpoint, cluster->action,
                                      cluster->relay_index);
    }
}

static void switch_cluster_report_multi_press(zigbee_switch_cluster *cluster,
                                              uint16_t event) {
    uint16_t previous = cluster->multistate_state;

    cluster->multistate_state = event;
    hal_zigbee_notify_attribute_changed(cluster->endpoint,
                                        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
                                        ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
    // Report the button state again, so that the next event is a change
    cluster->multistate_state = previous;
    hal_zigbee_notify_attribute_changed(cluster->endpoint,
                                        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
                                        ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
}

// No other press can follow: do what the counted short presses mean
static void switch_cluster_finish_short_presses(void *arg) {
    zigbee_switch_cluster *cluster = (zigbee_switch_cluster *)arg;
    uint8_t presses = cluster->short_press_cnt;

    cluster->short_press_cnt = 0;
    if (presses == 1) {
        switch_cluster_short_press_action(cluster);
    } else if (presses == 2) {
        switch_cluster_report_multi_press(cluster, MULTISTATE_DOUBLE_PRESS);
    } else if (presses == 3) {
        switch_cluster_report_multi_press(cluster, MULTISTATE_TRIPLE_PRESS);
    }
}

static void switch_cluster_count_short_press(zigbee_switch_cluster *cluster) {
    if (cluster->short_press_cnt < UINT8_MAX) {
        cluster->short_press_cnt++;
    }
    if (cluster->double_press_window_ms > 0) {
        hal_tasks_schedule(&cluster->short_press_task,
                           cluster->double_press_window_ms);
    } else {
        switch_cluster_finish_short_presses(cluster);
    }
}

void switch_cluster_on_button_press(zigbee_switch_cluster *cluster) {
#ifdef END_DEVICE
    poll_control_cluster_on_button_activity();
#endif

    if (cluster->short_press_cnt > 0) {
        hal_tasks_unschedule(&cluster->short_press_task);
    }

    if (cluster->mode == ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_TOGGLE) {
        // Toggle does not support modes (RISE, SHORT, LONG)
        if (cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED) {
            switch_cluster_relay_action_on(cluster);
        }
        switch_cluster_binding_action_on(cluster);
        cluster->multistate_state = MULTISTATE_POSITION_ON;
        hal_zigbee_notify_attribute_changed(
            cluster->endpoint, ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
            ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
        switch_cluster_flash_indicator(cluster);
        return;
    }

    if (cluster->relay_mode == ZCL_ONOFF_CONFIGURATION_RELAY_MODE_RISE) {
        switch_cluster_relay_action_on(cluster);
    }

    if (cluster->binded_mode == ZCL_ONOFF_CONFIGURATION_BINDED_MODE_RISE) {
        send_onoff_action_to_bindings(cluster->endpoint, cluster->action,
                                      cluster->relay_index);
    }

    cluster->multistate_state = MULTISTATE_PRESS;
    hal_zigbee_notify_attribute_changed(cluster->endpoint,
                                        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
                                        ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
    switch_cluster_flash_indicator(cluster);
}

void switch_cluster_on_button_release(zigbee_switch_cluster *cluster) {
#ifdef END_DEVICE
    poll_control_cluster_on_button_activity();
#endif

    if (cluster->mode == ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_TOGGLE) {
        // Toggle does not support modes (RISE, SHORT, LONG)
        if (cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED) {
            switch_cluster_relay_action_off(cluster);
        }
        switch_cluster_binding_action_off(cluster);
        cluster->multistate_state = MULTISTATE_POSITION_OFF;
        hal_zigbee_notify_attribute_changed(
            cluster->endpoint, ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
            ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
        switch_cluster_flash_indicator(cluster);
        return;
    }

    if (cluster->multistate_state != MULTISTATE_LONG_PRESS) {
        switch_cluster_count_short_press(cluster);
    } else {
        // This is end of long press, send zcl_level stop
        switch_cluster_level_stop(cluster, get_long_press_cluster(cluster));
    }

    cluster->multistate_state = MULTISTATE_NOT_PRESSED;
    hal_zigbee_notify_attribute_changed(cluster->endpoint,
                                        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
                                        ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
}

void switch_cluster_on_button_long_press(zigbee_switch_cluster *cluster) {
    if (cluster->mode == ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_TOGGLE) {
        // Toggle does not support modes (RISE, SHORT, LONG)
        return;
    }

    // Short presses and then a hold: the short presses are still due
    if (cluster->short_press_cnt > 0) {
        switch_cluster_finish_short_presses(cluster);
    }

    zigbee_switch_long_cluster *long_cluster = get_long_press_cluster(cluster);

    if (cluster->relay_mode == ZCL_ONOFF_CONFIGURATION_RELAY_MODE_LONG) {
        if (relay_index_is_valid(cluster->relay_index)) {
            relay_cluster_toggle(&relay_clusters[cluster->relay_index - 1]);
        }
    }
    if (long_cluster != NULL &&
        long_cluster->relay_mode == ZCL_ONOFF_CONFIGURATION_RELAY_MODE_LONG) {
        if (relay_index_is_valid(long_cluster->relay_index)) {
            relay_cluster_toggle(&relay_clusters[long_cluster->relay_index - 1]);
        }
    }

    if (cluster->binded_mode == ZCL_ONOFF_CONFIGURATION_BINDED_MODE_LONG) {
        send_onoff_action_to_bindings(cluster->endpoint, cluster->action,
                                      cluster->relay_index);
    }
    if (long_cluster != NULL) {
        send_onoff_action_to_bindings(long_cluster->endpoint, long_cluster->action,
                                      long_cluster->relay_index);
    }

    switch_cluster_level_control(cluster, long_cluster);

    cluster->multistate_state = MULTISTATE_LONG_PRESS;
    hal_zigbee_notify_attribute_changed(cluster->endpoint,
                                        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
                                        ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, true);
}

void synchronize_multistate_state(zigbee_switch_cluster *cluster) {
    if (cluster->mode == ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_TOGGLE) {
        if (cluster->button->pressed) {
            cluster->multistate_state = MULTISTATE_POSITION_ON;
        } else {
            cluster->multistate_state = MULTISTATE_POSITION_OFF;
        }
    } else {
        if (cluster->button->long_pressed) {
            cluster->multistate_state = MULTISTATE_LONG_PRESS;
        } else if (cluster->button->pressed) {
            cluster->multistate_state = MULTISTATE_PRESS;
        } else {
            cluster->multistate_state = MULTISTATE_NOT_PRESSED;
        }
    }
    hal_zigbee_notify_attribute_changed(cluster->endpoint,
                                        ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
                                        ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE, false);
}

void switch_cluster_on_write_attr(zigbee_switch_cluster *cluster,
                                  uint16_t attribute_id) {
    printf("Index at write attr: %d\r\n", cluster->switch_idx);
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_INDEX) {
        if (relay_clusters_cnt == 0) {
            cluster->relay_index = 0;
        } else if (cluster->relay_index < 1 || cluster->relay_index > relay_clusters_cnt) {
            cluster->relay_index = 1;
        }
    }
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_MODE) {
        synchronize_multistate_state(cluster);
        if (cluster->mode == ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_MOMENTARY_NC) {
            cluster->button->pressed_when_high = 1;
        } else {
            cluster->button->pressed_when_high = 0;
        }
    }
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_DOUBLE_PRESS_WINDOW) {
        if (cluster->double_press_window_ms > DOUBLE_PRESS_WINDOW_MAX_MS) {
            cluster->double_press_window_ms = DOUBLE_PRESS_WINDOW_MAX_MS;
        }
        hal_nvm_write(NV_ITEM_SWITCH_DOUBLE_PRESS_WINDOW(cluster->switch_idx),
                      sizeof(cluster->double_press_window_ms),
                      (uint8_t *)&cluster->double_press_window_ms);
        return;
    }
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_ACTIONS &&
        cluster->action == ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP) {
        group_toggle_prepare(cluster->endpoint);
    }
    switch_cluster_store_attrs_to_nv(cluster);
}

static void switch_cluster_load_double_press_window(
    zigbee_switch_cluster *cluster) {
    uint16_t window_ms = DOUBLE_PRESS_WINDOW_DEFAULT_MS;

    hal_nvm_status_t st = hal_nvm_read(
        NV_ITEM_SWITCH_DOUBLE_PRESS_WINDOW(cluster->switch_idx),
        sizeof(window_ms), (uint8_t *)&window_ms);

    if (st != HAL_NVM_SUCCESS || window_ms > DOUBLE_PRESS_WINDOW_MAX_MS) {
        window_ms = DOUBLE_PRESS_WINDOW_DEFAULT_MS;
    }
    cluster->double_press_window_ms = window_ms;
}

zigbee_switch_cluster_config nv_config_buffer;

void switch_cluster_store_attrs_to_nv(zigbee_switch_cluster *cluster) {
    nv_config_buffer.action      = cluster->action;
    nv_config_buffer.mode        = cluster->mode;
    nv_config_buffer.relay_index = cluster->relay_index;
    nv_config_buffer.relay_mode  = cluster->relay_mode;
    nv_config_buffer.button_long_press_duration =
        cluster->button->long_press_duration_ms;
    nv_config_buffer.level_move_rate = cluster->level_move_rate;
    nv_config_buffer.binded_mode     = cluster->binded_mode;
    hal_nvm_write(NV_ITEM_SWITCH_CLUSTER_DATA(cluster->switch_idx),
                  sizeof(zigbee_switch_cluster_config),
                  (uint8_t *)&nv_config_buffer);
}

void switch_cluster_load_attrs_from_nv(zigbee_switch_cluster *cluster) {
    hal_nvm_status_t st = hal_nvm_read(
        NV_ITEM_SWITCH_CLUSTER_DATA(cluster->switch_idx),
        sizeof(zigbee_switch_cluster_config), (uint8_t *)&nv_config_buffer);

    if (st != HAL_NVM_SUCCESS) {
        printf("No switch config in NV, using defaults\r\n");
        return;
    }
    cluster->action      = nv_config_buffer.action;
    cluster->mode        = nv_config_buffer.mode;
    cluster->relay_index = nv_config_buffer.relay_index;
    cluster->relay_mode  = nv_config_buffer.relay_mode;
    cluster->button->long_press_duration_ms =
        nv_config_buffer.button_long_press_duration;
    cluster->level_move_rate = nv_config_buffer.level_move_rate;
    cluster->binded_mode     = nv_config_buffer.binded_mode;

    // Validate relay_index to prevent out-of-bounds access
    if (relay_clusters_cnt == 0) {
        cluster->relay_index = 0;
    } else if (cluster->relay_index < 1 || cluster->relay_index > relay_clusters_cnt) {
        printf("Invalid relay_index %d in NV, resetting to default\r\n",
               cluster->relay_index);
        cluster->relay_index = cluster->switch_idx + 1;
    }
}

void switch_long_cluster_add_to_endpoint(zigbee_switch_long_cluster *cluster,
                                         hal_zigbee_endpoint *endpoint) {
    switch_long_cluster_by_endpoint[endpoint->endpoint] = cluster;
    cluster->endpoint = endpoint->endpoint;
    switch_long_cluster_load_attrs_from_nv(cluster);

    SETUP_ATTR(0, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_TYPE, ZCL_DATA_TYPE_ENUM8,
               ATTR_READONLY, switch_clusters[cluster->switch_idx].mode);
    SETUP_ATTR(1, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_ACTIONS,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE, cluster->action);
    SETUP_ATTR(2, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_BINDING_MODE,
               ZCL_DATA_TYPE_ENUM8, ATTR_READONLY,
               long_cluster_binded_mode_long);
    SETUP_ATTR(3, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_MODE,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE, cluster->relay_mode);
    SETUP_ATTR(4, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_INDEX,
               ZCL_DATA_TYPE_UINT8, ATTR_WRITABLE, cluster->relay_index);
    SETUP_ATTR(5, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_MOVE_COMMAND,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE, cluster->move_command);
    SETUP_ATTR(6, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_LEVEL_MOVE_DIRECTION,
               ZCL_DATA_TYPE_ENUM8, ATTR_WRITABLE,
               cluster->level_move_direction);
    SETUP_ATTR(7, ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_LEVEL_MOVE_RATE,
               ZCL_DATA_TYPE_UINT8, ATTR_WRITABLE, cluster->level_move_rate);

    endpoint->clusters[endpoint->cluster_count].cluster_id =
        ZCL_CLUSTER_ON_OFF_SWITCH_CONFIG;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 8;
    endpoint->clusters[endpoint->cluster_count].attributes      =
        cluster->attr_infos;
    endpoint->clusters[endpoint->cluster_count].is_server = 1;
    endpoint->cluster_count++;

    endpoint->clusters[endpoint->cluster_count].cluster_id      = ZCL_CLUSTER_ON_OFF;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 0;
    endpoint->clusters[endpoint->cluster_count].attributes      = NULL;
    endpoint->clusters[endpoint->cluster_count].is_server       = 0;
    endpoint->cluster_count++;

    endpoint->clusters[endpoint->cluster_count].cluster_id =
        ZCL_CLUSTER_LEVEL_CONTROL;
    endpoint->clusters[endpoint->cluster_count].attribute_count = 0;
    endpoint->clusters[endpoint->cluster_count].attributes      = NULL;
    endpoint->clusters[endpoint->cluster_count].is_server       = 0;
    endpoint->cluster_count++;
}

void switch_long_cluster_on_write_attr(zigbee_switch_long_cluster *cluster,
                                       uint16_t attribute_id) {
    printf("Index at write attr (long): %d\r\n", cluster->switch_idx);
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_INDEX) {
        if (relay_clusters_cnt == 0) {
            cluster->relay_index = 0;
        } else if (cluster->relay_index < 1 || cluster->relay_index > relay_clusters_cnt) {
            cluster->relay_index = 1;
        }
    }
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_RELAY_MODE) {
        if (cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED &&
            cluster->relay_mode != ZCL_ONOFF_CONFIGURATION_RELAY_MODE_LONG) {
            cluster->relay_mode = ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED;
        }
    }
    if (attribute_id == ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_MOVE_COMMAND) {
        if (cluster->move_command != ZCL_CMD_LEVEL_MOVE &&
            cluster->move_command != ZCL_CMD_LEVEL_MOVE_WITH_ON_OFF) {
            cluster->move_command = ZCL_CMD_LEVEL_MOVE_WITH_ON_OFF;
        }
    }
    if (attribute_id ==
        ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_LEVEL_MOVE_DIRECTION) {
        if (cluster->level_move_direction != ZCL_LEVEL_MOVE_UP &&
            cluster->level_move_direction != ZCL_LEVEL_MOVE_DOWN &&
            cluster->level_move_direction !=
            ZCL_LEVEL_MOVE_DIRECTION_ALTERNATE) {
            cluster->level_move_direction =
                ZCL_LEVEL_MOVE_DIRECTION_ALTERNATE;
        }
    }
    switch_long_cluster_store_attrs_to_nv(cluster);
}

zigbee_switch_long_cluster_config nv_long_config_buffer;

void switch_long_cluster_store_attrs_to_nv(
    zigbee_switch_long_cluster *cluster) {
    nv_long_config_buffer.action               = cluster->action;
    nv_long_config_buffer.relay_mode           = cluster->relay_mode;
    nv_long_config_buffer.relay_index          = cluster->relay_index;
    nv_long_config_buffer.move_command         = cluster->move_command;
    nv_long_config_buffer.level_move_direction = cluster->level_move_direction;
    nv_long_config_buffer.level_move_rate      = cluster->level_move_rate;
    hal_nvm_write(NV_ITEM_SWITCH_LONG_CLUSTER_DATA(cluster->switch_idx),
                  sizeof(zigbee_switch_long_cluster_config),
                  (uint8_t *)&nv_long_config_buffer);
}

void switch_long_cluster_load_attrs_from_nv(zigbee_switch_long_cluster *cluster) {
    hal_nvm_status_t st = hal_nvm_read(
        NV_ITEM_SWITCH_LONG_CLUSTER_DATA(cluster->switch_idx),
        sizeof(zigbee_switch_long_cluster_config), (uint8_t *)&nv_long_config_buffer);

    if (st != HAL_NVM_SUCCESS) {
        printf("No switch long config in NV, using defaults\r\n");
        return;
    }
    cluster->action               = nv_long_config_buffer.action;
    cluster->relay_mode           = nv_long_config_buffer.relay_mode;
    cluster->relay_index          = nv_long_config_buffer.relay_index;
    cluster->move_command         = nv_long_config_buffer.move_command;
    cluster->level_move_direction = nv_long_config_buffer.level_move_direction;
    cluster->level_move_rate      = nv_long_config_buffer.level_move_rate;
}
