#!/usr/bin/env python3
"""A stand-in for BlueZ (bluetoothd) on a private D-Bus, for MESHtop's Bluetooth link tests.

It plays the parts of BlueZ the radio link uses, as BlueZ's API documents describe them (doc/org.bluez.*.rst):
one adapter, devices that turn up in a scan, Device1.Pair/Connect/Disconnect, a pairing that asks the
caller's agent for the passkey, the Nordic UART service with AcquireNotify/AcquireWrite (socket pairs) or
StartNotify/WriteValue, and stopping and starting again under a new bus name. A control object
(test.FakeBlueZ at /test) lets the test runner move the radios about and read back what MESHtop did.

A pairing has two ends: BlueZ's ("bonded": it keeps a key for the radio) and the radio's ("key_ok": the
radio still has that key). A radio that was reset or reflashed, or another device using its address,
has bonded true and key_ok false: Connect() connects, then the link ends with Device1.Disconnected
reason org.bluez.Reason.Authentication, as when LE encryption with a stale key fails.

A radio with "connected": true has a link up when the stand-in starts, as BlueZ keeps one after the program
that made it has gone (Restart() drops it, as a BlueZ restart does). A connected radio doesn't advertise,
so a scan hears it only once the link is down.

Who is listening to a radio shows on its notification characteristic, as on a Pi (BlueZ 5.82, T1000-E):
NotifyAcquired is true while a program holds the socket AcquireNotify gave it, and goes false when that
socket closes (the program let go, or died: the link itself stays up); Notifying is true from StartNotify
until StopNotify, or until the program that asked leaves the bus. A link from before has neither.

Config "fail": {"GetManagedObjects": n, "RegisterAgent": n} refuses the first n calls of each, and
"power_error": "Failed" refuses to switch the adapter on (as when rfkill blocks it) until SetPowerError("").
"disconnect_reply_ms": n holds Device1.Disconnect (the link going down, and the answer) back n ms;
"objects_delay_ms": n holds GetManagedObjects' answer (as it was when asked) back n ms.
PowerOff(n) switches the adapter off from outside MESHtop, saying Powered false n times.

It never prints or records a passkey's value, only whether it was right.

Usage: fake_bluez.py --address <bus address> --config '<json>'   (run_ble_tests.py starts it)
"""
import argparse
import json
import socket
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

PROPS = "org.freedesktop.DBus.Properties"
OM = "org.freedesktop.DBus.ObjectManager"
ADAPTER = "org.bluez.Adapter1"
DEVICE = "org.bluez.Device1"
SERVICE = "org.bluez.GattService1"
CHAR = "org.bluez.GattCharacteristic1"
AGENT = "org.bluez.Agent1"
AGENT_MGR = "org.bluez.AgentManager1"
CTL = "test.FakeBlueZ"
NUS = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
ADAPTER_PATH = "/org/bluez/hci0"


class BzError(dbus.DBusException):
    def __init__(self, name, msg=""):
        super().__init__(msg or name)
        self._dbus_error_name = "org.bluez.Error." + name


def dev_path(addr):
    return ADAPTER_PATH + "/dev_" + addr.replace(":", "_")


def ay(data):
    return dbus.Array([dbus.Byte(b) for b in data], signature="y")


class Radio:
    """One device, as it is in the world: it outlives any one BlueZ run (bonds persist, like /var/lib/bluetooth)."""

    def __init__(self, c):
        self.addr = c["addr"]
        self.name = c["name"]
        self.rssi = c.get("rssi", -60)
        self.uuids = c.get("uuids", [NUS])
        self.pin = c.get("pin")  # None: takes any passkey (a lookalike that only wants to be paired with)
        self.bonded = c.get("bonded", False)  # BlueZ's end of the pairing
        self.key_ok = c.get("key_ok", True)  # the radio's end: it still has the key BlueZ has
        self.notify_error = c.get("notify_error")  # e.g. "NotAuthorized": AcquireNotify and StartNotify fail so
        self.in_range = c.get("in_range", True)
        self.linked = c.get("connected", False)  # a link from before the stand-in started (see the top)


class World:
    def __init__(self, cfg):
        self.cfg = cfg
        self.radios = {r["addr"]: Radio(r) for r in cfg.get("radios", [])}
        self.adapter_present = cfg.get("adapter", True)
        self.faults = dict(cfg.get("fail", {}))
        self.power_error = cfg.get("power_error", "")
        self.calls = []  # [method, device address or "", detail]
        self.writes = []  # {"via": "fd"|"WriteValue", "type": ..., "hex": ...}
        self.passkeys = []  # {"addr": ..., "ok": bool, "agent": "caller"|"default"}
        self.registrations = []  # every RegisterAgent: {"daemon": n, "capability": ...}
        self.default_requests = 0
        self.listings = 0  # GetManagedObjects calls answered
        self.pair_in_progress = ""
        self.daemon = None
        self.daemons = 0

    def fault(self, method):
        """True (and noted in calls) while this method still has refusals left."""
        if self.faults.get(method, 0) <= 0:
            return False
        self.faults[method] -= 1
        self.calls.append([method, "", "refused"])
        return True

    def snapshot(self):
        d = self.daemon
        return {
            "calls": self.calls,
            "writes": self.writes,
            "passkeys": self.passkeys,
            "registrations": self.registrations,
            "default_requests": self.default_requests,
            "listings": self.listings,
            "pair_in_progress": self.pair_in_progress,
            "agents": [{"sender": s, "path": p} for s, (p, _) in d.agents.items()] if d else [],
            "running": d is not None,
            "daemons": self.daemons,
            "connected": [a for a, dev in (d.devices.items() if d else []) if dev.props.get("Connected")],
            "notify_mode": {a: dev.notify_mode() for a, dev in (d.devices.items() if d else [])},
            # what BlueZ shows of it: [NotifyAcquired, Notifying] on the radio's notification characteristic
            "listening": {a: [bool(dev.tx.props["NotifyAcquired"]), bool(dev.tx.props["Notifying"])]
                          for a, dev in (d.devices.items() if d else []) if dev.tx},
            "bonded": [a for a, r in self.radios.items() if r.bonded],
        }


class PObj(dbus.service.Object):
    """An exported object with one interface and its properties."""

    def __init__(self, d, path, iface, props):
        self.d, self.path, self.iface, self.props = d, path, iface, props
        super().__init__(d.conn, path)

    def managed(self):
        return {self.iface: dbus.Dictionary(self.props, signature="sv")}

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        if iface != self.iface or name not in self.props:
            raise BzError("InvalidArguments")
        return self.props[name]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        return dbus.Dictionary(self.props if iface == self.iface else {}, signature="sv")

    @dbus.service.method(PROPS, in_signature="ssv")
    def Set(self, iface, name, value):
        self.set_prop(name, value)

    def set_prop(self, name, value):
        raise BzError("NotSupported")

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    def update(self, **kv):
        self.props.update(kv)
        self.PropertiesChanged(self.iface, dbus.Dictionary(kv, signature="sv"), dbus.Array([], signature="s"))

    def invalidate(self, *names):
        for n in names:
            self.props.pop(n, None)
        self.PropertiesChanged(self.iface, dbus.Dictionary({}, signature="sv"), dbus.Array(names, signature="s"))


class Root(dbus.service.Object):
    def __init__(self, d):
        self.d = d
        super().__init__(d.conn, "/")

    @dbus.service.method(OM, out_signature="a{oa{sa{sv}}}", async_callbacks=("ok", "err"))
    def GetManagedObjects(self, ok=None, err=None):
        w = self.d.w
        if w.fault("GetManagedObjects"):  # as the bus does when its policy refuses the call
            return err(dbus.DBusException("Rejected send message", name="org.freedesktop.DBus.Error.AccessDenied"))
        w.listings += 1
        objs = dbus.Dictionary({dbus.ObjectPath(p): o.managed() for p, o in self.d.objs.items()}, signature="oa{sa{sv}}")
        if w.cfg.get("objects_delay_ms"):
            GLib.timeout_add(w.cfg["objects_delay_ms"], lambda: ok(objs) and False)
        else:
            ok(objs)

    @dbus.service.signal(OM, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass


class AgentManager(dbus.service.Object):
    def __init__(self, d):
        self.d = d
        super().__init__(d.conn, "/org/bluez")

    @dbus.service.method(AGENT_MGR, in_signature="os", sender_keyword="sender")
    def RegisterAgent(self, path, capability, sender=None):
        if self.d.w.fault("RegisterAgent"):
            raise BzError("Failed", "refused for the test")
        if sender in self.d.agents:
            raise BzError("AlreadyExists")
        self.d.agents[sender] = (str(path), str(capability))
        self.d.w.registrations.append({"daemon": self.d.n, "capability": str(capability)})

    @dbus.service.method(AGENT_MGR, in_signature="o", sender_keyword="sender")
    def UnregisterAgent(self, path, sender=None):
        if self.d.agents.get(sender, ("",))[0] != str(path):
            raise BzError("DoesNotExist")
        del self.d.agents[sender]
        if self.d.default_agent == sender:
            self.d.default_agent = None
        self.d.w.calls.append(["UnregisterAgent", "", ""])

    @dbus.service.method(AGENT_MGR, in_signature="o", sender_keyword="sender")
    def RequestDefaultAgent(self, path, sender=None):
        self.d.w.default_requests += 1
        if sender not in self.d.agents:
            raise BzError("DoesNotExist")
        self.d.default_agent = sender


class Adapter(PObj):
    def __init__(self, d):
        super().__init__(d, ADAPTER_PATH, ADAPTER, {
            "Address": dbus.String("00:1A:7D:DA:71:13"),
            "Name": dbus.String("fake-bluez"),
            "Powered": dbus.Boolean(d.w.cfg.get("powered", False)),
            "Discovering": dbus.Boolean(False),
        })
        self.discovery = set()

    def set_prop(self, name, value):
        if name != "Powered":
            raise BzError("NotSupported")
        if value and self.d.w.power_error:
            self.d.w.calls.append(["SetPowered", "", "refused"])
            raise BzError(self.d.w.power_error, "Failed to set mode: Failed (0x03)")
        self.d.w.calls.append(["SetPowered", "", bool(value)])
        self.update(Powered=dbus.Boolean(bool(value)))

    @dbus.service.method(ADAPTER, in_signature="a{sv}")
    def SetDiscoveryFilter(self, f):
        self.d.w.calls.append(["SetDiscoveryFilter", "", {str(k): str(v) for k, v in f.items()}])

    @dbus.service.method(ADAPTER, sender_keyword="sender")
    def StartDiscovery(self, sender=None):
        if not self.props["Powered"]:
            raise BzError("NotReady")
        if sender in self.discovery:
            raise BzError("InProgress")
        self.discovery.add(sender)
        self.d.w.calls.append(["StartDiscovery", "", ""])
        self.update(Discovering=dbus.Boolean(True))
        for i, r in enumerate(self.d.w.radios.values()):  # each radio is heard a moment apart
            GLib.timeout_add(300 + 200 * i, self.heard, r.addr)

    def heard(self, addr):
        r = self.d.w.radios.get(addr)
        if self.d.w.daemon is self.d and self.props["Discovering"] and r and r.in_range:
            if r.addr in self.d.devices and self.d.devices[r.addr].props["Connected"]:
                return False  # a connected radio doesn't advertise: nothing to hear
            if r.addr in self.d.devices:
                self.d.devices[r.addr].update(RSSI=dbus.Int16(r.rssi))
            else:  # new to BlueZ: announced with its signal level, as InterfacesAdded does
                self.d.device(r, rssi=r.rssi)
        return False

    @dbus.service.method(ADAPTER, sender_keyword="sender")
    def StopDiscovery(self, sender=None):
        if sender not in self.discovery:
            raise BzError("Failed", "No discovery started")
        self.discovery.discard(sender)
        self.d.w.calls.append(["StopDiscovery", "", ""])
        if not self.discovery:
            self.update(Discovering=dbus.Boolean(False))
            for dev in self.d.devices.values():  # BlueZ forgets signal levels when discovery ends
                if "RSSI" in dev.props:
                    dev.invalidate("RSSI")

    @dbus.service.method(ADAPTER, in_signature="o")
    def RemoveDevice(self, path):
        dev = next((x for x in self.d.devices.values() if x.path == str(path)), None)
        if not dev:
            raise BzError("DoesNotExist")
        self.d.w.calls.append(["RemoveDevice", dev.r.addr, ""])
        dev.r.bonded = False
        dev.drop()
        self.d.unexport(dev)
        del self.d.devices[dev.r.addr]


class Chr(PObj):
    def __init__(self, dev, path, uuid, flags, extra=None):
        props = {"UUID": dbus.String(uuid), "Service": dbus.ObjectPath(dev.svc_path), "Flags": dbus.Array(flags, signature="s")}
        props.update(extra or {})
        super().__init__(dev.d, path, CHAR, props)
        self.dev = dev
        self.sock = None  # our end of an acquired socket pair
        self.watch = None
        self.notify_owner = None  # StartNotify's caller, watched until it leaves the bus

    def acquire(self, mtu):
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        ours.setblocking(False)
        self.sock = ours
        self.watch = GLib.io_add_watch(ours.fileno(), GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, self.on_sock)
        fd = dbus.types.UnixFd(theirs.fileno())  # dbus-python keeps its own copy
        theirs.close()
        return (fd, dbus.UInt16(mtu))

    def release(self):
        if self.watch:
            GLib.source_remove(self.watch)
            self.watch = None
        if self.sock:
            self.sock.close()
            self.sock = None
            self.let_go()
        if self.notify_owner:
            self.notify_owner.cancel()
            self.notify_owner = None

    def let_go(self):
        """The acquired notification socket is closed: nobody holds the characteristic now."""
        if self.props.get("NotifyAcquired"):
            self.update(NotifyAcquired=dbus.Boolean(False))

    def on_sock(self, fd, cond):
        if cond & GLib.IO_IN:
            try:
                data = self.sock.recv(4096)
            except BlockingIOError:
                return True
            if data:
                if self.iface_uuid() == RX:  # one packet = one write without response
                    self.dev.d.w.writes.append({"via": "fd", "type": "command", "hex": data.hex()})
                return True
        # hang-up, error or end of file: MESHtop let go (or died), so the lock is free again
        self.watch = None
        self.sock.close()
        self.sock = None
        self.let_go()
        return False

    def iface_uuid(self):
        return str(self.props["UUID"])

    @dbus.service.method(CHAR, in_signature="a{sv}", out_signature="hq")
    def AcquireNotify(self, options):
        w = self.dev.d.w
        w.calls.append(["AcquireNotify", self.dev.r.addr, ""])
        if self.iface_uuid() != TX or not w.cfg.get("acquire", True):
            raise BzError("NotSupported")
        if self.dev.r.notify_error:
            raise BzError(self.dev.r.notify_error)
        if self.sock or self.props.get("Notifying"):
            raise BzError("NotPermitted")
        answer = self.acquire(w.cfg.get("notify_mtu", 247))
        self.update(NotifyAcquired=dbus.Boolean(True))
        return answer

    @dbus.service.method(CHAR, in_signature="a{sv}", out_signature="hq")
    def AcquireWrite(self, options):
        w = self.dev.d.w
        w.calls.append(["AcquireWrite", self.dev.r.addr, ""])
        if self.iface_uuid() != RX or not w.cfg.get("acquire", True) or "write-without-response" not in self.props["Flags"]:
            raise BzError("NotSupported")
        if self.sock:
            raise BzError("NotPermitted")
        return self.acquire(w.cfg.get("write_mtu", 247))

    @dbus.service.method(CHAR, sender_keyword="sender")
    def StartNotify(self, sender=None):
        self.dev.d.w.calls.append(["StartNotify", self.dev.r.addr, ""])
        if self.dev.r.notify_error:
            raise BzError(self.dev.r.notify_error)
        if self.sock:
            raise BzError("NotPermitted")
        self.update(Notifying=dbus.Boolean(True))
        if self.notify_owner:
            self.notify_owner.cancel()
        self.notify_owner = self.dev.d.conn.watch_name_owner(sender, self.on_notify_owner)

    def on_notify_owner(self, owner):
        if not owner and self.props.get("Notifying"):  # StartNotify's caller left the bus: BlueZ ends its session
            self.update(Notifying=dbus.Boolean(False))

    @dbus.service.method(CHAR)
    def StopNotify(self):
        self.dev.d.w.calls.append(["StopNotify", self.dev.r.addr, ""])
        self.update(Notifying=dbus.Boolean(False))

    @dbus.service.method(CHAR, in_signature="aya{sv}")
    def WriteValue(self, value, options):
        if self.sock:  # "While an AcquireWrite lock is held, WriteValue returns NotPermitted"
            raise BzError("NotPermitted")
        self.dev.d.w.writes.append({"via": "WriteValue", "type": str(options.get("type", "")), "hex": bytes(value).hex()})


class Device(PObj):
    def __init__(self, d, r, rssi=None):
        super().__init__(d, dev_path(r.addr), DEVICE, {
            "Address": dbus.String(r.addr),
            "AddressType": dbus.String("random"),
            "Name": dbus.String(r.name),
            "Alias": dbus.String(r.name),
            "Paired": dbus.Boolean(r.bonded),
            "Bonded": dbus.Boolean(r.bonded),
            "Trusted": dbus.Boolean(False),
            "Connected": dbus.Boolean(False),
            "ServicesResolved": dbus.Boolean(False),
            "UUIDs": dbus.Array(r.uuids, signature="s"),
            "Adapter": dbus.ObjectPath(ADAPTER_PATH),
        })
        if rssi is not None:
            self.props["RSSI"] = dbus.Int16(rssi)
        self.r = r
        self.svc_path = self.path + "/service0010"
        self.gatt = []
        self.tx = self.rx = None

    def notify_mode(self):
        if self.tx and self.tx.sock:
            return "fd"
        if self.tx and self.tx.props.get("Notifying"):
            return "value"
        return ""

    def services_up(self):
        w = self.d.w
        svc = PObj(self.d, self.svc_path, SERVICE, {"UUID": dbus.String(NUS), "Primary": dbus.Boolean(True), "Device": dbus.ObjectPath(self.path)})
        tx_extra = {"Notifying": dbus.Boolean(False), "NotifyAcquired": dbus.Boolean(False)}
        rx_extra = {}
        if w.cfg.get("mtu_prop") is not None:
            rx_extra["MTU"] = dbus.UInt16(w.cfg["mtu_prop"])
        self.tx = Chr(self, self.svc_path + "/char0011", TX, ["read", "notify"], tx_extra)
        self.rx = Chr(self, self.svc_path + "/char0013", RX, w.cfg.get("rx_flags", ["write", "write-without-response"]), rx_extra)
        self.gatt = [svc, self.tx, self.rx]
        for o in self.gatt:
            self.d.export(o)
        GLib.timeout_add(100, self.resolved)

    def resolved(self):
        if self.d.w.daemon is self.d and self.props["Connected"] and self.gatt:
            self.update(ServicesResolved=dbus.Boolean(True))
        return False

    def drop(self):
        """The link goes down: sockets close (the HUP MESHtop sees), services go, Connected false."""
        for c in (self.tx, self.rx):
            if c:
                c.release()
        if self.props["ServicesResolved"]:
            self.update(ServicesResolved=dbus.Boolean(False))
        if self.props["Connected"]:
            self.update(Connected=dbus.Boolean(False))
        for o in reversed(self.gatt):
            self.d.unexport(o)
        self.gatt = []
        self.tx = self.rx = None

    @dbus.service.signal(DEVICE, signature="ss")
    def Disconnected(self, reason, message):
        pass

    def auth_failure(self):
        """The link ends because the other end refused the key (or the PIN): Disconnected(Authentication)
        and Connected false, in the order the config says (BlueZ doesn't promise one). Config
        "disconnected_signal": false is a BlueZ too old to send the signal."""
        w = self.d.w
        signal = w.cfg.get("disconnected_signal", True)
        first = w.cfg.get("auth_signal_first", True)
        if signal and first:
            self.Disconnected("org.bluez.Reason.Authentication", "Authentication Failure")
        self.drop()
        if signal and not first:
            self.Disconnected("org.bluez.Reason.Authentication", "Authentication Failure")

    def key_refused(self):
        if self.d.w.daemon is self.d and self.props["Connected"]:
            self.d.w.calls.append(["KeyRefused", self.r.addr, ""])
            self.auth_failure()
        return False

    def agent_for(self, sender):
        if sender in self.d.agents:
            return sender, "caller"
        if self.d.default_agent:
            return self.d.default_agent, "default"
        return None, ""

    @dbus.service.method(DEVICE, sender_keyword="sender", async_callbacks=("ok", "err"))
    def Pair(self, sender=None, ok=None, err=None):
        w = self.d.w
        w.calls.append(["Pair", self.r.addr, ""])
        if self.r.bonded:
            return err(BzError("AlreadyExists"))
        if not self.r.in_range:
            GLib.timeout_add(500, lambda: err(BzError("ConnectionAttemptFailed")) and False)
            return
        agent, kind = self.agent_for(sender)
        if not agent:
            return err(BzError("AuthenticationRejected", "no agent"))
        self.update(Connected=dbus.Boolean(True))
        w.pair_in_progress = self.r.addr
        path, _ = self.d.agents[agent]

        def answer(passkey):
            w.pair_in_progress = ""
            right = self.r.pin is None or int(passkey) == self.r.pin
            w.passkeys.append({"addr": self.r.addr, "ok": right, "agent": kind})
            if not right:
                self.auth_failure()
                return err(BzError("AuthenticationFailed"))
            self.r.bonded = self.r.key_ok = True
            self.update(Paired=dbus.Boolean(True), Bonded=dbus.Boolean(True))
            self.services_up()
            ok()

        def refused(e):
            w.pair_in_progress = ""
            w.passkeys.append({"addr": self.r.addr, "ok": False, "agent": kind, "error": e.get_dbus_name()})
            self.update(Connected=dbus.Boolean(False))
            err(BzError("AuthenticationRejected"))

        def ask():
            if w.daemon is self.d:
                self.d.conn.call_async(agent, path, AGENT, "RequestPasskey", "o", [dbus.ObjectPath(self.path)], answer, refused, timeout=30)
            return False

        GLib.timeout_add(w.cfg.get("pair_delay_ms", 0) + 50, ask)

    @dbus.service.method(DEVICE, async_callbacks=("ok", "err"))
    def Connect(self, ok=None, err=None):
        w = self.d.w
        w.calls.append(["Connect", self.r.addr, ""])
        if not self.r.in_range:
            GLib.timeout_add(500, lambda: err(BzError("Failed", "le-connection-abort-by-local")) and False)
            return
        if not self.r.bonded:
            return err(BzError("Failed", "not paired"))
        self.update(Connected=dbus.Boolean(True))
        if self.r.key_ok:
            self.services_up()
        else:  # encryption with the key BlueZ kept fails a moment later: no services, then the link ends
            GLib.timeout_add(w.cfg.get("auth_fail_ms", 250), self.key_refused)
        ok()

    @dbus.service.method(DEVICE, async_callbacks=("ok", "err"))
    def Disconnect(self, ok=None, err=None):
        """BlueZ answers once the link is down: at once here, or "disconnect_reply_ms" later."""
        w = self.d.w
        w.calls.append(["Disconnect", self.r.addr, ""])
        if not self.props["Connected"]:
            return err(BzError("NotConnected"))

        def down():
            self.drop()
            ok()
            return False

        if w.cfg.get("disconnect_reply_ms"):
            GLib.timeout_add(w.cfg["disconnect_reply_ms"], down)
        else:
            down()

    @dbus.service.method(DEVICE)
    def CancelPairing(self):
        self.d.w.calls.append(["CancelPairing", self.r.addr, ""])


class Daemon:
    """One run of bluetoothd: its own bus connection, so a restart comes back under a new unique name."""

    def __init__(self, w, address):
        w.daemons += 1
        self.w, self.n = w, w.daemons
        self.conn = dbus.bus.BusConnection(address)
        self.agents = {}  # sender -> (path, capability)
        self.default_agent = None
        self.objs = {}
        self.devices = {}
        self.root = Root(self)
        self.mgr = AgentManager(self)
        self.adapter = None
        if w.adapter_present:
            self.add_adapter()
        for r in w.radios.values():  # paired devices are known from the start, as BlueZ loads them from disk
            if r.bonded or r.linked:
                dev = self.device(r)
                if r.linked and self.n == 1:  # the link from before, services and all; a restart drops it
                    dev.props["Connected"] = dbus.Boolean(True)
                    dev.services_up()
        self.name = dbus.service.BusName("org.bluez", self.conn)
        w.daemon = self

    def export(self, o):
        self.objs[o.path] = o
        self.root.InterfacesAdded(dbus.ObjectPath(o.path), o.managed())

    def unexport(self, o):
        if self.objs.pop(o.path, None) is not None:
            o.remove_from_connection()
            self.root.InterfacesRemoved(dbus.ObjectPath(o.path), dbus.Array([o.iface], signature="s"))

    def add_adapter(self):
        self.adapter = Adapter(self)
        self.export(self.adapter)

    def remove_adapter(self):
        for addr, dev in list(self.devices.items()):
            dev.drop()
            self.unexport(dev)
        self.devices.clear()
        self.unexport(self.adapter)
        self.adapter = None

    def device(self, r, rssi=None):
        if r.addr not in self.devices:
            self.devices[r.addr] = Device(self, r, rssi)
            self.export(self.devices[r.addr])
        return self.devices[r.addr]

    def stop(self):
        for dev in self.devices.values():
            for c in (dev.tx, dev.rx):
                if c:
                    c.release()
        for o in list(self.objs.values()) + [self.root, self.mgr]:
            o.remove_from_connection()
        self.objs.clear()
        self.name = None  # a BusName gives its name up when let go of
        self.conn.close()
        self.w.daemon = None


class Control(dbus.service.Object):
    def __init__(self, conn, w, address):
        super().__init__(conn, "/test")
        self.w, self.address = w, address

    def dev(self, addr):
        d = self.w.daemon
        if not d or addr not in d.devices:
            raise dbus.DBusException("no such device: " + addr)
        return d.devices[addr]

    @dbus.service.method(CTL, out_signature="s")
    def State(self):
        return json.dumps(self.w.snapshot())

    @dbus.service.method(CTL, in_signature="ss", out_signature="s")
    def Notify(self, addr, hexdata):
        """The radio sends a frame: through the acquired socket, or as a Value change after StartNotify."""
        dev = self.dev(addr)
        data = bytes.fromhex(hexdata)
        if dev.tx and dev.tx.sock:
            dev.tx.sock.send(data)
            return "fd"
        if dev.tx and dev.tx.props.get("Notifying"):
            dev.tx.update(Value=ay(data))
            return "value"
        return "none"

    @dbus.service.method(CTL, in_signature="s")
    def NotifyWrongType(self, addr):
        dev = self.dev(addr)
        dev.tx.PropertiesChanged(CHAR, dbus.Dictionary({"Value": dbus.String("not bytes")}, signature="sv"), dbus.Array([], signature="s"))

    @dbus.service.method(CTL, in_signature="s")
    def DropLink(self, addr):
        """The radio goes out of range or is switched off while connected."""
        self.dev(addr).drop()

    @dbus.service.method(CTL, in_signature="s")
    def SetPowerError(self, name):
        self.w.power_error = str(name)

    @dbus.service.method(CTL, in_signature="u")
    def PowerOff(self, times):
        """The adapter is switched off from outside (bluetoothctl, rfkill): Powered goes false, said
        `times` times (one switch-off can be reported more than once), then links and discovery end."""
        a = self.w.daemon.adapter
        a.props["Powered"] = dbus.Boolean(False)
        for _ in range(int(times)):
            a.PropertiesChanged(ADAPTER, dbus.Dictionary({"Powered": dbus.Boolean(False)}, signature="sv"), dbus.Array([], signature="s"))
        for dev in a.d.devices.values():
            dev.drop()
        a.discovery.clear()
        if a.props["Discovering"]:
            a.update(Discovering=dbus.Boolean(False))

    @dbus.service.method(CTL, in_signature="sb")
    def SetInRange(self, addr, on):
        self.w.radios[addr].in_range = bool(on)

    @dbus.service.method(CTL, in_signature="u")
    def Restart(self, ms):
        """bluetoothd stops now and starts again ms later (agents and the adapter's power are forgotten)."""
        self.w.daemon.stop()
        GLib.timeout_add(int(ms), lambda: Daemon(self.w, self.address) and False)

    @dbus.service.method(CTL)
    def AddAdapter(self):
        self.w.adapter_present = True
        self.w.daemon.add_adapter()

    @dbus.service.method(CTL)
    def RemoveAdapter(self):
        self.w.adapter_present = False
        self.w.daemon.remove_adapter()

    @dbus.service.method(CTL, in_signature="ss", out_signature="s", async_callbacks=("ok", "err"))
    def PokeAgent(self, addr, method, ok=None, err=None):
        """BlueZ asks MESHtop's agent something about the device addr. The answer comes back as "ok:..."
        or "err:<D-Bus error name>"; a passkey given back is never shown, only that one was."""
        d = self.w.daemon
        if not d.agents:
            return ok("err:no agent registered")
        sender, (path, _) = next(iter(d.agents.items()))
        p = dbus.ObjectPath(dev_path(addr))
        sig, args = {
            "RequestPasskey": ("o", [p]),
            "RequestPinCode": ("o", [p]),
            "RequestConfirmation": ("ou", [p, dbus.UInt32(123456)]),
            "RequestAuthorization": ("o", [p]),
            "AuthorizeService": ("os", [p, NUS]),
            "DisplayPasskey": ("ouq", [p, dbus.UInt32(123456), dbus.UInt16(0)]),
        }[method]
        d.conn.call_async(sender, path, AGENT, method, sig, args,
                          lambda *r: ok("ok:" + ("<a passkey>" if method == "RequestPasskey" else repr(r))),
                          lambda e: ok("err:" + str(e.get_dbus_name())), timeout=10)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--address", required=True)
    ap.add_argument("--config", required=True)
    a = ap.parse_args()
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    w = World(json.loads(a.config))
    ctl_conn = dbus.bus.BusConnection(a.address)
    ctl = Control(ctl_conn, w, a.address)  # noqa: F841
    Daemon(w, a.address)
    # Last, as the runner waits for this name. Kept in a variable: a BusName nothing holds gives its name up.
    ctl_name = dbus.service.BusName(CTL, ctl_conn)  # noqa: F841
    print("fake BlueZ up", flush=True)
    GLib.MainLoop().run()


if __name__ == "__main__":
    sys.exit(main())
