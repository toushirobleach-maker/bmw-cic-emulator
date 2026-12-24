"""Acceptance tests.  Each test module drives the emulator only through the control client and the unit API; `cic test` runs them.

REGISTRY: name -> (module, function, kind).  kind: boot tests run first and save the snapshots the others start from; phone tests need the
phone (`cic test --phone`)."""
import importlib

REGISTRY = {
    'boot': ('boot', 'run', 'boot'),
    'boot-installer': ('boot', 'run', 'boot'),
    'boot-apps': ('boot', 'run', 'boot'),
    'import-boot': ('importing', 'run_boot', 'boot'),
    'installer': ('external', 'run_installer', 'test'),       # longest first: this is the run order
    'guard': ('external', 'run_guard', 'test'),
    'usb': ('importing', 'run_usb', 'test'),
    'firmware-import': ('importing', 'run_ssh', 'test'),
    'aa-conf': ('aa', 'run_conf', 'test'),
    'aa-ui': ('aa', 'run_ui', 'test'),
    'apps': ('apps', 'run', 'test'),
    'apps-start': ('apps', 'run_start', 'test'),
    'status': ('status', 'run', 'test'),
    'doom': ('doom', 'run', 'test'),
    'rescue-crash': ('rescue', 'run_crash', 'test'),
    'rescue-freeze': ('rescue', 'run_freeze', 'test'),
    'nav': ('nav', 'run', 'test'),
    'settings': ('settings', 'run', 'test'),
    'shadow': ('shadow', 'run', 'test'),
    'watchdog': ('watchdog', 'run', 'test'),
    'displayoff': ('displayoff', 'run', 'test'),
    'accept': ('accept', 'run', 'test'),
    'aa-route': ('aa', 'run_route', 'test'),
    'input': ('input', 'run', 'test'),
    'moip': ('moip', 'run', 'test'),
    'shadow-offline': ('shadow', 'run_offline', 'test'),
    'guard-offline': ('offline', 'run_guard', 'test'),
    'audits': ('offline', 'run_audits', 'test'),
    'aa': ('aa', 'run_aa', 'phone'),
}


def load(name: str):
    """the test function of a registered test"""
    mod, fn, _ = REGISTRY[name]
    return getattr(importlib.import_module('.' + mod, __name__), fn)
