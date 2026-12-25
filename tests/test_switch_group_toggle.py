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
        device.zcl_switch_relay_mode_set(ep + 2, ZCL_ONOFF_CONFIGURATION_RELAY_MODE_DETACHED)
    device.zcl_switch_actions_set(EP, ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP)
    device.clear_events()


@pytest.fixture
def two_buttons(device: Device, group_toggle: None) -> None:
    device.zcl_switch_actions_set(OTHER_EP, ZCL_ONOFF_CONFIGURATION_SWITCH_ACTION_TOGGLE_GROUP)
    device.clear_events()


def press(device: Device, pin: str = PIN) -> None:
    device.click_button(pin)
    device.status()  # returns after the simulated switch handled the release


def sent(device: Device, ep: int = EP) -> list[int]:
    return [c.cmd for c in device.zcl_list_cmds(ep, ZCL_CLUSTER_ON_OFF)]


def answer(device: Device, payload: bytes, ep: int = EP, addr: int = 0x1001) -> None:
    device.receive_read_rsp(ep, ZCL_CLUSTER_ON_OFF, payload, addr)


LIGHTS = [0x1001, 0x1002, 0x1003]


def steps(device: Device, ms: int, step: int = 50) -> None:
    for _ in range(ms // step):
        device.step_time(step)
    device.status()  # returns after all events of these steps


def direct(device: Device, ep: int = EP) -> list[tuple[int, int]]:
    """Commands that were sent directly to one light: (address, command)"""
    return [
        (int(e.payload["addr"], 16), int(e.payload["cmd"], 16))
        for e in device._events
        if e.kind == "zcl_cmd_unicast" and int(e.payload["ep"]) == ep
    ]


def learn(device: Device, lights: list[int] = LIGHTS, pin: str = PIN, ep: int = EP) -> None:
    """First press: all lights are off and answer the group question"""
    press(device, pin)
    for addr in lights:
        answer(device, LIGHT_OFF, ep, addr)
    steps(device, 3000)  # end of the learning time
    assert sent(device, ep) == [ZCL_CMD_ONOFF_ON]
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
    steps(device, 300)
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
    learn(device)
    press(device)
    steps(device, 1000, 10)
    assert 4 <= device.count_events("zcl_request_pending_data") <= 9


def test_learning_polls_are_limited(device: Device):
    press(device)
    steps(device, 2000, 10)
    assert device.count_events("zcl_request_pending_data") <= 18


def test_second_button_does_not_lose_first_press(device: Device, two_buttons: None):
    press(device, OTHER_PIN)
    press(device)
    assert sent(device, OTHER_EP) == []
    answer(device, LIGHT_ON, OTHER_EP)
    assert sent(device, OTHER_EP) == [ZCL_CMD_ONOFF_OFF]
    assert sent(device) == []
    answer(device, LIGHT_OFF, addr=0x3001)
    steps(device, 300)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]
    assert sent(device, OTHER_EP) == [ZCL_CMD_ONOFF_OFF]


def test_answer_for_other_button_is_ignored(device: Device, two_buttons: None):
    press(device)
    answer(device, LIGHT_ON, OTHER_EP)
    assert sent(device) == []
    assert sent(device, OTHER_EP) == []


def test_press_works_again_after_finish(device: Device):
    press(device)
    answer(device, LIGHT_ON)
    steps(device, 1200)
    press(device)
    answer(device, LIGHT_OFF)
    steps(device, 300)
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
        steps(device, 1200)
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
    steps(device, 3000)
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
        steps(device, 600)
        assert sent(device) == [ZCL_CMD_ONOFF_ON]
        steps(device, 1000)
    # A light was removed: search for new lights in the background
    device.clear_events()
    steps(device, 2500)
    assert device.count_events("zcl_read_send") == 1


def test_no_answer_from_known_lights_learns_again(device: Device):
    learn(device)
    press(device)
    for _ in range(12):
        device.step_time(50)
    assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
    assert direct(device) == []  # a repeated Toggle would be wrong
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_send") == 1
    assert device.count_events("zcl_read_unicast") == 0


def test_lights_are_learned_again_after_interval(device: Device):
    learn(device)
    device.step_time(11 * 60 * 1000)
    assert device.count_events("zcl_read_send") == 0  # no message without a press
    # The press itself uses the known lights and does not wait
    press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
    assert device.count_events("zcl_read_send") == 0
    steps(device, 2100)
    assert device.count_events("zcl_read_send") == 1
    for addr in [*LIGHTS, 0x1004]:
        answer(device, LIGHT_OFF, addr=addr)
    steps(device, 2500)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]  # learning sends no command
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == 4


def relearn(device: Device, lights: list[int]) -> None:
    device.step_time(11 * 60 * 1000)
    press(device)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    steps(device, 2100)
    for addr in lights:
        answer(device, LIGHT_OFF, addr=addr)
    steps(device, 2500)
    device.clear_events()


def test_removed_light_is_forgotten(device: Device):
    learn(device)
    relearn(device, LIGHTS[:2])
    relearn(device, LIGHTS)  # one lost answer does not remove a light
    relearn(device, LIGHTS[:2])
    press(device)
    assert device.count_events("zcl_read_unicast") == 3
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    relearn(device, LIGHTS[:2])
    press(device)
    assert device.count_events("zcl_read_unicast") == 2


def test_lost_group_question_keeps_known_lights(device: Device):
    learn(device)
    relearn(device, [])
    relearn(device, [])
    press(device)
    assert device.count_events("zcl_read_unicast") == 3


def test_late_answer_is_learned(device: Device):
    """A light that answers after the command must be in the list too"""
    press(device)
    answer(device, LIGHT_OFF, addr=LIGHTS[0])
    answer(device, LIGHT_OFF, addr=LIGHTS[1])
    steps(device, 700)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]
    answer(device, LIGHT_OFF, addr=LIGHTS[2])
    steps(device, 2000)
    device.clear_events()
    # Only the late light is on now
    press(device)
    answer(device, LIGHT_OFF, addr=LIGHTS[0])
    answer(device, LIGHT_OFF, addr=LIGHTS[1])
    steps(device, 350)
    assert sent(device) == []  # still waits for the third light
    answer(device, LIGHT_ON, addr=LIGHTS[2])
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]


def test_press_during_learning_does_not_use_partial_list(device: Device):
    press(device)
    answer(device, LIGHT_OFF, addr=LIGHTS[0])
    steps(device, 1300)
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_send") == 1
    assert device.count_events("zcl_read_unicast") == 0


def test_command_is_repeated_directly_to_each_light(device: Device):
    learn(device)
    press(device)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
    assert direct(device) == []
    steps(device, 100)
    assert direct(device) == [(addr, ZCL_CMD_ONOFF_OFF) for addr in LIGHTS]
    steps(device, 2000)
    assert len(direct(device)) == len(LIGHTS)
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]


def test_first_press_repeats_command_directly(device: Device):
    press(device)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    for addr in LIGHTS[1:]:
        answer(device, LIGHT_ON, addr=addr)
    steps(device, 450)
    assert direct(device) == [(addr, ZCL_CMD_ONOFF_OFF) for addr in LIGHTS]


def test_fast_press_uses_last_command(device: Device):
    """During a fade, the lights can still report the old state"""
    learn(device)
    press(device)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    device.clear_events()
    for expected in (ZCL_CMD_ONOFF_ON, ZCL_CMD_ONOFF_OFF, ZCL_CMD_ONOFF_ON):
        steps(device, 300)
        device.clear_events()
        press(device)
        assert sent(device) == [expected]
        assert device.count_events("zcl_read_unicast") == 0
    steps(device, 100)
    assert direct(device) == [(addr, ZCL_CMD_ONOFF_ON) for addr in LIGHTS]


def test_old_direct_command_is_not_sent_after_next_press(device: Device):
    learn(device)
    press(device)
    device.press_button(PIN)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
    device.clear_events()
    device.release_button(PIN)  # 60 ms, before the direct Off
    steps(device, 500)
    assert sent(device) == [ZCL_CMD_ONOFF_ON]
    assert direct(device) == [(addr, ZCL_CMD_ONOFF_ON) for addr in LIGHTS]


@pytest.mark.parametrize(
    ("presses", "state", "expected"),
    [
        (2, LIGHT_ON, ZCL_CMD_ONOFF_ON),
        (3, LIGHT_ON, ZCL_CMD_ONOFF_OFF),
        (2, LIGHT_OFF, ZCL_CMD_ONOFF_OFF),
        (3, LIGHT_OFF, ZCL_CMD_ONOFF_ON),
    ],
)
def test_presses_before_the_answer_are_counted(
    device: Device, presses: int, state: bytes, expected: int
):
    learn(device)
    for _ in range(presses):
        press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)
    for addr in LIGHTS:
        answer(device, state, addr=addr)
    assert sent(device) == [expected]


@pytest.mark.parametrize(("presses", "expected"), [(2, []), (3, [ZCL_CMD_ONOFF_TOGGLE])])
def test_counted_presses_without_answer(device: Device, presses: int, expected: list[int]):
    for _ in range(presses):
        press(device)
    steps(device, 600)
    assert sent(device) == expected


def test_two_buttons_for_the_same_lights(device: Device, two_buttons: None):
    learn(device, pin=OTHER_PIN, ep=OTHER_EP)
    device.step_time(2000)
    learn(device)
    press(device)
    device.press_button(OTHER_PIN)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    assert sent(device) == [ZCL_CMD_ONOFF_OFF]
    device.release_button(OTHER_PIN)
    device.status()
    assert sent(device, OTHER_EP) == [ZCL_CMD_ONOFF_ON]
    steps(device, 500)
    assert direct(device) == []
    assert direct(device, OTHER_EP) == [(addr, ZCL_CMD_ONOFF_ON) for addr in LIGHTS]


def test_other_lights_do_not_use_last_command(device: Device, two_buttons: None):
    learn(device, [0x3001], pin=OTHER_PIN, ep=OTHER_EP)
    device.step_time(2000)
    learn(device)
    press(device)
    device.press_button(OTHER_PIN)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    device.clear_events()
    device.release_button(OTHER_PIN)
    device.status()
    assert device.count_events("zcl_read_unicast") == 1
    answer(device, LIGHT_ON, OTHER_EP, 0x3001)
    # The direct commands of the first button are not lost
    assert direct(device) == [(addr, ZCL_CMD_ONOFF_OFF) for addr in LIGHTS]
    steps(device, 100)
    assert direct(device, OTHER_EP) == [(0x3001, ZCL_CMD_ONOFF_OFF)]


def test_hold_makes_last_command_invalid(device: Device):
    learn(device)
    press(device)
    answer(device, LIGHT_ON, addr=LIGHTS[0])
    device.press_button(PIN)
    device.step_time(850)
    device.release_button(PIN)
    device.status()
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)


def test_lights_are_learned_before_first_press(device: Device, two_buttons: None):
    steps(device, 2100)
    assert device.count_events("zcl_read_send") == 1
    for addr in LIGHTS:
        answer(device, LIGHT_ON, EP, addr)
    steps(device, 4100)
    assert device.count_events("zcl_read_send") == 2  # then the other button
    for addr in LIGHTS:
        answer(device, LIGHT_ON, OTHER_EP, addr)
    steps(device, 2500)
    assert sent(device) == sent(device, OTHER_EP) == []
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)


def test_learning_stops_without_answers(device: Device, two_buttons: None):
    steps(device, 120_000, 100)
    assert device.count_events("zcl_read_send") == 6  # 3 for each button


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


def test_buttons_keep_separate_lists(device: Device, two_buttons: None):
    learn(device)
    press(device, OTHER_PIN)
    assert device.count_events("zcl_read_send") == 1
    answer(device, LIGHT_ON, OTHER_EP, addr=0x3001)
    device.clear_events()
    press(device)
    assert device.count_events("zcl_read_unicast") == len(LIGHTS)
