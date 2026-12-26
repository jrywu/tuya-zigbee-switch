"""Double press on battery switches: on by default.

A separate file, because the fixtures of test_switch_double_press.py start a
router first. The end device build then finds another device type and leaves
the network.
"""

from client import StubProc
from conftest import Device
from test_switch_double_press import get_window, press, sent, set_window, step
from zcl_consts import ZCL_CMD_ONOFF_TOGGLE

END_DEVICE_CMD = ["./build/stub/stub_end_device"]
BATTERY_CONFIG = "StubManufacturer;StubDevice;SA0u;SA1u;BTC5;M;"


def test_battery_switch_has_it_on_by_default():
    with StubProc(cmd=END_DEVICE_CMD, device_config=BATTERY_CONFIG) as proc:
        device = Device(proc)
        assert get_window(device, 1) == 300
        assert get_window(device, 2) == 300
        device.clear_events()
        press(device)
        step(device, 250)
        assert sent(device) == []
        step(device, 60)
        assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]
        press(device)
        press(device)
        step(device, 1000)
        assert sent(device) == [ZCL_CMD_ONOFF_TOGGLE]


def test_battery_switch_keeps_it_off_after_restart():
    with StubProc(cmd=END_DEVICE_CMD, device_config=BATTERY_CONFIG) as proc:
        set_window(Device(proc), 0)
    with StubProc(cmd=END_DEVICE_CMD, device_config=BATTERY_CONFIG) as proc:
        device = Device(proc)
        assert get_window(device, 1) == 0
        assert get_window(device, 2) == 300
