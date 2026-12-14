"""Read the machine power source, read-only (Win32 GetSystemPowerStatus).

Why: the engine has no power-source telemetry (`build/deepseek_performance/battery/REPORT.md`
§Verdict 1), so an A/B that claims anything about AC vs DC must carry the machine state per
run. This module never changes power settings; it only reads them.

CLI: python tools/power_source.py   ->  {"source": "AC", "battery_percent": 100, ...}
"""
import ctypes


class _SYSTEM_POWER_STATUS(ctypes.Structure):
    _fields_ = [("ACLineStatus", ctypes.c_ubyte),
                ("BatteryFlag", ctypes.c_ubyte),
                ("BatteryLifePercent", ctypes.c_ubyte),
                ("Reserved1", ctypes.c_ubyte),
                ("BatteryLifeTime", ctypes.c_ulong),
                ("BatteryFullLifeTime", ctypes.c_ulong)]


def status():
    s = _SYSTEM_POWER_STATUS()
    if not ctypes.windll.kernel32.GetSystemPowerStatus(ctypes.byref(s)):
        return {"source": "unknown", "battery_percent": None, "battery_flag": None,
                "error": "GetSystemPowerStatus failed"}
    return {
        "source": {0: "DC", 1: "AC", 255: "unknown"}.get(s.ACLineStatus, "unknown"),
        "battery_percent": None if s.BatteryLifePercent == 255 else int(s.BatteryLifePercent),
        "battery_flag": None if s.BatteryFlag == 255 else int(s.BatteryFlag),
    }


if __name__ == "__main__":
    import json
    print(json.dumps(status()))
