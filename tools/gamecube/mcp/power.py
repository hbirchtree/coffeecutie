"""What switches the console on and off, chosen by GC_POWER:

  homeassistant  a switch there: HASS_HOST, HASS_TOKEN, HASS_ENTITY
  command        shell commands: GC_POWER_ON, GC_POWER_OFF
  none           a person

A new one is a class here with on() and off(), which raise PowerError when
they can't. Whether it worked isn't theirs to say: the rig senses that."""

import json
import os
import subprocess
import urllib.error
import urllib.request


class PowerError(Exception):
    pass


def setting(name, default=None):
    value = os.environ.get(name, default)
    if not value:
        raise PowerError(f"{name} is not set")
    return value


class HomeAssistant:
    def __init__(self):
        self.url = setting("HASS_HOST").rstrip("/") + "/api/services/switch/"
        self.token = setting("HASS_TOKEN")
        self.entity = setting("HASS_ENTITY", "switch.gamecube_power")

    def call(self, service):
        request = urllib.request.Request(
            self.url + service, json.dumps({"entity_id": self.entity}).encode(),
            {"Authorization": f"Bearer {self.token}",
             "Content-Type": "application/json"})
        try:
            urllib.request.urlopen(request, timeout=10).close()
        except urllib.error.HTTPError as e:
            raise PowerError(f"Home Assistant answered {e.code}") from None
        except OSError as e:
            raise PowerError(f"Home Assistant can't be reached: {e}") from None

    def on(self):
        self.call("turn_on")

    def off(self):
        self.call("turn_off")


class Command:
    def __init__(self):
        self.commands = setting("GC_POWER_ON"), setting("GC_POWER_OFF")

    def run(self, command):
        try:
            done = subprocess.run(command, shell=True, capture_output=True,
                                  text=True, stdin=subprocess.DEVNULL, timeout=30)
        except subprocess.TimeoutExpired:
            raise PowerError(f"`{command}` took over 30 s") from None
        if done.returncode:
            raise PowerError(f"`{command}` failed: {done.stderr.strip()[-300:]}")

    def on(self):
        self.run(self.commands[0])

    def off(self):
        self.run(self.commands[1])


class Nobody:
    def on(self):
        raise PowerError("nothing here can switch the console on (GC_POWER=none):"
                         " ask the user to")

    def off(self):
        raise PowerError("nothing here can switch the console off (GC_POWER=none):"
                         " ask the user to")


BACKENDS = {"homeassistant": HomeAssistant, "command": Command, "none": Nobody}


def chosen():
    name = os.environ.get("GC_POWER") or (
        "homeassistant" if os.environ.get("HASS_TOKEN") else "none")
    if name not in BACKENDS:
        raise PowerError(f"GC_POWER={name}: not one of {', '.join(BACKENDS)}")
    return name, BACKENDS[name]()
