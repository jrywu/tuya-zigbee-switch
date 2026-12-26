"""Multi press: hold back short presses, send one action or one report."""

import pytest

from client import StubProc
from conftest import Device
from zcl_consts import (
    ZCL_ATTR_MULTISTATE_INPUT_PRESENT_VALUE,
    ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_DOUBLE_PRESS_WINDOW,
    ZCL_CLUSTER_LEVEL_CONTROL,
    ZCL_CLUSTER_MULTISTATE_INPUT_BASIC,
    ZCL_CLUSTER_ON_OFF,
    ZCL_CLUSTER_ON_OFF_SWITCH_CONFIG,
    ZCL_CMD_ONOFF_OFF,
    ZCL_CMD_ONOFF_TOGGLE,
    ZCL_ONOFF_CONFIGURATION_BINDED_MODE_SHORT,
    ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP,
    ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_MOMENTARY,
)

CONFIG = "StubManufacturer;StubDevice;SA0u;SA1u;"
EP = 1
PIN = "A0"
WINDOW_MS = 200


@pytest.fixture
def device_config() -> str:
    return CONFIG


def set_window(device: Device, value: int, ep: int = EP) -> None:
    device.write_zigbee_attr(
        ep, ZCL_CLUSTER_ON_OFF_SWITCH_CONFIG,
        ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_DOUBLE_PRESS_WINDOW, value,
    )


def get_window(device: Device, ep: int = EP) -> int:
    return int(device.read_zigbee_attr(
        ep, ZCL_CLUSTER_ON_OFF_SWITCH_CONFIG,
        ZCL_ATTR_ONOFF_CONFIGURATION_SWITCH_DOUBLE_PRESS_WINDOW,
    ))


@pytest.fixture(autouse=True)
def momentary(device: Device) -> None:
    for ep in (1, 2):
        device.zcl_switch_mode_set(ep, ZCL_ONOFF_CONFIGURATION_SWITCH_TYPE_MOMENTARY)
        device.zcl_switch_binding_mode_set(ep, ZCL_ONOFF_CONFIGURATION_BINDED_MODE_SHORT)
    device.clear_events()


def press(device: Device, pin: str = PIN) -> None:
    device.click_button(pin)
    device.status()  # returns after the simulated switch handled the release


def step(device: Device, ms: int) -> None:
    device.step_time(ms)
    device.status()


def sent(device: Device, ep: int = EP) -> list[int]:
    return [c.cmd for c in device.zcl_list_cmds(ep, ZCL_CLUSTER_ON_OFF)]


def reports(device: Device) -> int:
    return device.count_events("zcl_attr_change")


def test_off_by_default_and_press_is_immediate(device: Device):
    assert get_window(device) == 0
    press(device)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    press(device)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE] * 2
    assert reports(device) == 4  # press and released, two times


def test_single_press_is_sent_after_window(device: Device):
    set_window(device, WINDOW_MS)
    press(device)
    step(device, WINDOW_MS - 50)
    assert sent(device) == []
    step(device, 60)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    step(device, 1000)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]


def test_double_press_sends_only_the_report(device: Device):
    set_window(device, WINDOW_MS)
    device.clear_events()
    press(device)
    press(device)
    step(device, 1000)
    assert sent(device) == []
    # 2 x (press, released), double press, released
    assert reports(device) == 6
    assert int(device.zcl_switch_get_multistate_value(EP)) == 0


def test_two_slow_presses_are_two_presses(device: Device):
    set_window(device, WINDOW_MS)
    device.clear_events()
    for _ in range(2):
        press(device)
        step(device, WINDOW_MS + 10)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE] * 2
    assert reports(device) == 4


def test_double_press_waits_for_a_third_press(device: Device):
    set_window(device, WINDOW_MS)
    device.clear_events()
    press(device)
    press(device)
    step(device, WINDOW_MS - 50)
    assert reports(device) == 4
    step(device, 60)
    assert reports(device) == 6


def test_triple_press_sends_only_the_report(device: Device):
    set_window(device, WINDOW_MS)
    device.clear_events()
    for _ in range(3):
        press(device)
    step(device, 1000)
    assert sent(device) == []
    assert reports(device) == 8  # 3 x (press, released), triple press, released
    assert int(device.zcl_switch_get_multistate_value(EP)) == 0


def test_more_presses_do_nothing(device: Device):
    set_window(device, WINDOW_MS)
    device.clear_events()
    for _ in range(5):
        press(device)
    step(device, 1000)
    assert sent(device) == []
    assert reports(device) == 10
    press(device)
    step(device, WINDOW_MS + 10)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]


def test_double_press_then_hold_reports_and_dims(device: Device):
    set_window(device, WINDOW_MS)
    device.clear_events()
    press(device)
    press(device)
    device.press_button(PIN)
    step(device, 1000)
    # 2 x (press, released), press, double press, press, long press
    assert reports(device) == 8
    assert sent(device) == []
    assert len(device.zcl_list_cmds(EP, ZCL_CLUSTER_LEVEL_CONTROL)) == 1
    device.release_button(PIN)
    step(device, 1000)
    assert sent(device) == []
    assert len(device.zcl_list_cmds(EP, ZCL_CLUSTER_LEVEL_CONTROL)) == 2


def test_press_then_hold_sends_press_and_dims(device: Device):
    set_window(device, WINDOW_MS)
    press(device)
    device.press_button(PIN)
    step(device, 1000)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    assert len(device.zcl_list_cmds(EP, ZCL_CLUSTER_LEVEL_CONTROL)) == 1
    device.release_button(PIN)
    step(device, 1000)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    assert len(device.zcl_list_cmds(EP, ZCL_CLUSTER_LEVEL_CONTROL)) == 2


def test_other_button_is_not_delayed(device: Device):
    set_window(device, WINDOW_MS)
    press(device)
    press(device, "A1")
    assert sent(device, 2) == [ZCL_CMD_ONOFF_TOGGLE]
    step(device, WINDOW_MS)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]


def test_window_has_a_limit(device: Device):
    set_window(device, 5000)
    assert get_window(device) == 1000


def test_window_is_kept_after_restart():
    with StubProc(device_config=CONFIG) as proc:
        set_window(Device(proc), 250, 2)
    with StubProc(device_config=CONFIG) as proc:
        device = Device(proc)
        assert get_window(device, 2) == 250
        assert get_window(device, 1) == 0


def test_works_with_group_toggle(device: Device):
    device.zcl_switch_actions_set(EP, ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP)
    set_window(device, WINDOW_MS)
    device.clear_events()
    press(device)
    press(device)
    step(device, 1000)
    assert device.count_events("zcl_read_send") == 0
    press(device)
    step(device, WINDOW_MS + 10)
    assert device.count_events("zcl_read_send") == 1
    device.receive_read_rsp(EP, ZCL_CLUSTER_ON_OFF, bytes([0, 0, 0, 0x10, 1]))
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
