"""Group toggle: read the state of all bound lights, then send one common command."""

import pytest

from conftest import Device
from zcl_consts import (
    ZCL_CLUSTER_ON_OFF,
    ZCL_CMD_ONOFF_OFF,
    ZCL_CMD_ONOFF_ON,
    ZCL_CMD_ONOFF_TOGGLE,
    ZCL_ONOFF_CONFIGURATION_BINDED_MODE_SHORT,
    ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED,
    ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP,
    ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SIMPLE,
    ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_MOMENTARY,
)

EP = 2
OTHER_EP = 1
PIN = "A1"
OTHER_PIN = "A0"
LIGHT_ON = bytes([0x00, 0x00, 0x00, 0x10, 0x01])
LIGHT_OFF = bytes([0x00, 0x00, 0x00, 0x10, 0x00])
UNSUPPORTED = bytes([0x00, 0x00, 0x86])


@pytest.fixture
def device_config() -> str:
    return "StubManufacturer;StubDevice;SA0u;SA1u;"


@pytest.fixture(autouse=True)
def group_toggle(device: Device) -> None:
    for ep in (OTHER_EP, EP):
        device.zcl_switch_mode_set(ep, ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_MOMENTARY)
        device.zcl_switch_binding_mode_set(ep, ZCL_ONOFF_CONFIGURATION_BINDED_MODE_SHORT)
        device.zcl_switch_actions_set(ep, ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP)
        device.zcl_switch_relay_mode_set(ep + 2, ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED)
    device.clear_events()


def press(device: Device, pin: str = PIN) -> None:
    device.click_button(pin)
    device.status()  # returns after the simulated switch handled the release


def sent(device: Device, ep: int = EP) -> list[int]:
    return [c.cmd for c in device.zcl_list_cmds(ep, ZCL_CLUSTER_ON_OFF)]


def answer(device: Device, payload: bytes, ep: int = EP, addr: int = 0x1001) -> None:
    device.receive_read_rsp(ep, ZCL_CLUSTER_ON_OFF, payload, addr)


LIGHTS = [0x1001, 0x1002, 0x1003]


def learn(device: Device, lights: list[int] = LIGHTS) -> None:
    """First press: all lights are off and answer the group question"""
    press(device)
    for addr in lights:
        answer(device, LIGHT_OFF, addr=addr)
    for _ in range(4):
        device.step_time(60)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]
    device.clear_events()


def test_press_reads_state_and_sends_nothing_yet(device: Device):
    press(device)
    assert device.count_events("zcl_read_send") == 1
    assert sent(device) == []


def test_any_light_on_sends_off_at_once(device: Device):
    press(device)
    answer(device, LIGHT_OFF)
    assert sent(device) == []
    answer(device, LIGHT_ON)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
    # Later answers and the timeout do not send a second command
    answer(device, LIGHT_ON)
    answer(device, LIGHT_OFF)
    device.step_time(1000)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]


def test_all_lights_off_sends_on(device: Device):
    press(device)
    for _ in range(5):
        answer(device, LIGHT_OFF)
    assert sent(device) == []
    for _ in range(4):
        device.step_time(60)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]
    device.step_time(1000)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]


def test_no_answer_sends_plain_toggle(device: Device):
    press(device)
    for _ in range(12):
        device.step_time(50)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]


@pytest.mark.parametrize("payload", [UNSUPPORTED, bytes([0x00]), bytes([0x01, 0x00, 0x00, 0x10, 0x01])])
def test_error_answer_is_ignored(device: Device, payload: bytes):
    press(device)
    answer(device, payload)
    for _ in range(12):
        device.step_time(50)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]


def test_polls_are_limited(device: Device):
    press(device)
    for _ in range(100):
        device.step_time(10)
    assert 4 <= device.count_events("zcl_request_pending_data") <= 8


def test_second_button_does_not_lose_first_press(device: Device):
    press(device, OTHER_PIN)
    press(device)
    assert sent(device, OTHER_EP) == [ZCL_CMD_ONOFF_TOGGLE]
    answer(device, LIGHT_ON)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
    assert sent(device, OTHER_EP) == [ZCL_CMD_ONOFF_TOGGLE]


def test_answer_for_other_button_is_ignored(device: Device):
    press(device)
    answer(device, LIGHT_ON, OTHER_EP)
    assert sent(device) == []
    assert sent(device, OTHER_EP) == []


def test_press_works_again_after_finish(device: Device):
    press(device)
    answer(device, LIGHT_ON)
    press(device)
    answer(device, LIGHT_OFF)
    for _ in range(4):
        device.step_time(60)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF, ZCL_CMD_ONOFF_ON]


def test_plain_toggle_is_unchanged(device: Device):
    device.zcl_switch_actions_set(EP, ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_SIMPLE)
    device.clear_events()
    press(device)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    assert device.count_events("zcl_read_send") == 0


def test_next_presses_ask_known_lights_without_group_message(device: Device):
    learn(device)
    for _ in range(3):
        press(device)
        answer(device, LIGHT_ON, addr=LIGHTS[1])
    assert device.count_events("zcl_read_send") == 0
    assert device.count_events("zcl_read_unicast") == 3 * len(LIGHTS)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF] * 3


def test_all_known_lights_off_sends_on_without_wait(device: Device):
    learn(device)
    press(device)
    for addr in LIGHTS[:-1]:
        answer(device, LIGHT_OFF, addr=addr)
    answer(device, LIGHT_OFF, addr=LIGHTS[0])  # a repeated answer does not count
    assert sent(device) == []
    answer(device, LIGHT_OFF, addr=LIGHTS[-1])
    assert sent(device) == [ZCL_CMD_ONOFF_ON]


def test_lights_are_learned_after_early_off(device: Device):
    press(device)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    for addr in LIGHTS[1:]:
        answer(device, LIGHT_ON, addr=addr)
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)


def test_silent_light_is_dropped_after_three_misses(device: Device):
    learn(device)
    for asked in (3, 3, 3, 2):
        device.clear_events()
        press(device)
        assert device.count_events("zcl_read_unicast") == asked
        for addr in LIGHTS[:2]:
            answer(device, LIGHT_OFF, addr=addr)
        for _ in range(4):
            device.step_time(60)
        assert sent(device) == [ZCL_CMD_ONOFF_ON]


def test_no_answer_from_known_lights_learns_again(device: Device):
    learn(device)
    press(device)
    for _ in range(12):
        device.step_time(50)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_send") == 1
    assert device.count_events("zcl_read_unicast") == 0


def test_lights_are_learned_again_after_interval(device: Device):
    learn(device)
    device.step_time(11 * 60 * 1000)
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_send") == 1
    # The known lights are off: no wait, and a new light is added
    answer(device, LIGHT_OFF, addr=0x1004)
    for addr in LIGHTS:
        answer(device, LIGHT_OFF, addr=addr)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == 4


def test_large_group_always_uses_group_question(device: Device):
    learn(device, [0x2000 + i for i in range(9)])
    press(device)
    assert device.count_events("zcl_read_send") == 1
    assert device.count_events("zcl_read_unicast") == 0


def test_eight_lights_fit(device: Device):
    lights = [0x2000 + i for i in range(8)]
    learn(device, lights)
    press(device)
    assert device.count_events("zcl_read_unicast") == 8
    for addr in lights:
        assert sent(device) == []
        answer(device, LIGHT_OFF, addr=addr)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]


def test_buttons_keep_separate_lists(device: Device):
    learn(device)
    press(device, OTHER_PIN)
    assert device.count_events("zcl_read_send") == 1
    answer(device, LIGHT_ON, OTHER_EP, addr=0x3001)
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)
