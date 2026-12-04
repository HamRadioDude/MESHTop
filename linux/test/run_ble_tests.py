#!/usr/bin/env python3
"""MESHtop's radio link tests, Bluetooth first:   make -C linux ble-test

Each test starts its own private dbus-daemon, the stand-in BlueZ (fake_bluez.py) on it, and the harness
(build/ble_harness: the real link code, driven over stdin) with DBUS_SYSTEM_BUS_ADDRESS pointing at it,
and HARNESS_SERIAL_DIR at a folder of its own, where a test puts pretend USB ports (ptys).
It checks what the link told the UI (the harness's events), what it did to BlueZ (the stand-in's record),
and that the radio's PIN appears nowhere in what either of them printed. Each of those processes runs in
a process group of its own; at the end, none of them may be left running, nor any test folder left over.

Needs: dbus-daemon, python3-dbus and python3-gi (Debian/Ubuntu: apt install dbus-daemon python3-dbus python3-gi).
Usage: run_ble_tests.py <path to ble_harness> [test name ...]
"""
import json
import os
import pty
import signal
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import tty

try:
    import dbus
except ImportError:
    sys.exit("run_ble_tests.py needs python3-dbus (apt install python3-dbus python3-gi)")

HERE = os.path.dirname(os.path.abspath(__file__))
PIN = 482915  # the radio's PIN in these tests: distinctive, so finding it in a log means a leak
RADIO, EVIL, SPEAKER = "C0:FF:EE:00:00:01", "C0:FF:EE:00:00:66", "C0:FF:EE:00:00:99"
NUS = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"


def dev_path(addr):
    return "/org/bluez/hci0/dev_" + addr.replace(":", "_")


def radio(**kw):
    r = {"addr": RADIO, "name": "MeshCore-Radio", "rssi": -70, "uuids": [NUS], "pin": PIN}
    r.update(kw)
    return r


def evil(**kw):  # a lookalike: same service, louder, and it takes any PIN it's given
    r = {"addr": EVIL, "name": "MeshCore-evil", "rssi": -40, "uuids": [NUS], "pin": None}
    r.update(kw)
    return r


SPEAKER_DEV = {"addr": SPEAKER, "name": "JBL Speaker", "rssi": -30, "uuids": ["0000110b-0000-1000-8000-00805f9b34fb"]}


class Fail(Exception):
    pass


def check(cond, what):
    if not cond:
        raise Fail(what)


GROUPS, FOLDERS = [], []  # every process group and test folder this run made, for the leftover check


def start(args, **kw):
    """A process in a process group of its own, so it and anything it starts can be stopped together."""
    p = subprocess.Popen(args, start_new_session=True, **kw)
    GROUPS.append(p.pid)
    return p


def stop(p):
    """Ends p and anything else in its process group: SIGTERM, then SIGKILL. p is reaped last, so until
    then its group id can't belong to anyone else. One already reaped (it exited and was waited for) is
    left alone; leftovers() still sees anything its group left behind."""
    if p.returncode is not None:
        return
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(p.pid, sig)
        except ProcessLookupError:
            break
        end = time.time() + 5
        while time.time() < end:
            try:
                if os.waitid(os.P_PID, p.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT):  # exited, not yet reaped
                    break
            except ChildProcessError:
                break
            time.sleep(0.05)
        else:
            continue  # still running after 5 s: SIGKILL
        break
    try:
        os.killpg(p.pid, signal.SIGKILL)  # whatever else is in the group
    except ProcessLookupError:
        pass
    p.wait()


def leftovers():
    """Processes still alive in any group this run made, and test folders still on disk."""
    left = []
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/stat") as f:
                stat = f.read()
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmd = f.read().replace(b"\0", b" ").decode(errors="replace").strip()
        except OSError:
            continue  # gone meanwhile
        fields = stat[stat.rindex(")") + 2:].split()  # state, ppid, pgrp, ...
        if int(fields[2]) in GROUPS:
            left.append(f"pid {pid} ({fields[0]}): {cmd[:120]}")
    left += [f"folder {d}" for d in FOLDERS if os.path.exists(d)]
    return left


class Harness:
    def __init__(self, path, env):
        self.p = start([path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True, bufsize=1)
        self.out, self.err, self.q = [], [], queue.Queue()
        threading.Thread(target=self._read, args=(self.p.stdout, self.out, True), daemon=True).start()
        threading.Thread(target=self._read, args=(self.p.stderr, self.err, False), daemon=True).start()

    def _read(self, stream, store, answers):
        for line in stream:
            line = line.rstrip("\n")
            store.append(line)
            if answers and (line.startswith("ok") or line.startswith("fail")):
                self.q.put(line)

    def cmd(self, c, timeout=None):
        """Sends one command; returns its "ok ..." line, raises Fail on "fail ...". The harness's own
        timeout is inside the command; ours only guards against it hanging."""
        self.p.stdin.write(c + "\n")
        self.p.stdin.flush()
        try:
            ans = self.q.get(timeout=timeout or 120)
        except queue.Empty:
            raise Fail(f"no answer to {c.split()[0]}")
        if ans.startswith("fail"):
            raise Fail(f"{c.split()[0]} {' '.join(c.split()[1:3])}: {ans}")
        return ans

    def log(self):
        return "\n".join(self.out + self.err)

    def close(self):
        """Asks it to quit; returns its exit code (None if it had to be stopped)."""
        try:
            if self.p.poll() is None:
                self.p.stdin.write("quit\n")
                self.p.stdin.flush()
                self.p.wait(5)
        except Exception:
            pass
        rc = self.p.returncode
        stop(self.p)
        return rc


OPENED = []  # every Env a test opened, so a failure can show what each printed


class Env:
    """A private bus, the stand-in BlueZ, a data folder, and (via harness()) the link."""

    def __init__(self, harness_path, cfg, saved=None):
        self.harness_path, self.cfg, self.saved = harness_path, cfg, saved
        self.h = self.bus = self.fake = None
        self.hs = []  # every harness started here, in order (self.h: the last)
        self.output, self.rc = "", None
        OPENED.append(self)

    def __enter__(self):
        self.tmp = tempfile.mkdtemp(prefix="meshtop-ble-")
        FOLDERS.append(self.tmp)
        try:
            return self._start()
        except BaseException:  # nothing half-started may outlive a failed start
            self._stop()
            raise

    def _start(self):
        conf = os.path.join(self.tmp, "bus.conf")
        with open(conf, "w") as f:
            f.write("""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>custom</type><listen>unix:dir=%s</listen><auth>EXTERNAL</auth>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy>
</busconfig>""" % self.tmp)
        self.bus = start(["dbus-daemon", "--config-file=" + conf, "--nofork", "--print-address=1"], stdout=subprocess.PIPE, text=True)
        self.address = self.bus.stdout.readline().strip()
        check(self.address.startswith("unix:"), "dbus-daemon didn't start")
        self.fake_out = []
        self.fake = start([sys.executable, os.path.join(HERE, "fake_bluez.py"), "--address", self.address, "--config", json.dumps(self.cfg)],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        threading.Thread(target=lambda: [self.fake_out.append(l.rstrip("\n")) for l in self.fake.stdout], daemon=True).start()
        self.conn = dbus.bus.BusConnection(self.address)
        for _ in range(100):
            if self.conn.name_has_owner("test.FakeBlueZ") or self.fake.poll() is not None:
                break
            time.sleep(0.1)
        if not self.conn.name_has_owner("test.FakeBlueZ"):
            time.sleep(0.2)  # its last words
            raise Fail("the stand-in BlueZ didn't start: " + " | ".join(self.fake_out[-5:]))
        self.ctl = dbus.Interface(self.conn.get_object("test.FakeBlueZ", "/test"), "test.FakeBlueZ")
        self.data = os.path.join(self.tmp, "data")
        self.serial = os.path.join(self.tmp, "serial")  # the harness's only place to find USB ports
        os.makedirs(self.serial)
        self.rfkill = os.path.join(self.tmp, "rfkill")  # and to read rfkill's switches
        os.makedirs(self.rfkill)
        if self.saved:
            os.makedirs(os.path.join(self.data, "nvs"))
            with open(os.path.join(self.data, "nvs", "scopething.txt"), "w") as f:
                f.write("radio_addr\t%s\n" % self.saved.lower())
        return self

    def harness(self, **env):
        e = dict(os.environ)
        e.pop("MESHTOP_RADIO", None)
        e.update({"DBUS_SYSTEM_BUS_ADDRESS": self.address, "MESHTOP_DATA": self.data, "MESHTOP_RADIO": "ble", "HARNESS_SERIAL_DIR": self.serial,
                  "HARNESS_RFKILL_DIR": self.rfkill})
        for k, v in env.items():
            if v is None:
                e.pop(k, None)
            else:
                e[k] = v
        self.h = Harness(self.harness_path, e)
        self.hs.append(self.h)
        return self.h

    def state(self):
        return json.loads(str(self.ctl.State()))

    def wait(self, pred, what, timeout=15):
        end = time.time() + timeout
        while time.time() < end:
            s = self.state()
            if pred(s):
                return s
            time.sleep(0.1)
        raise Fail(f"timed out waiting for {what}; stand-in BlueZ's record: {json.dumps(self.state())[:1500]}")

    def calls(self, method, addr=None):
        return [c for c in self.state()["calls"] if c[0] == method and (addr is None or c[1] == addr)]

    def saved_radio(self):
        try:
            with open(os.path.join(self.data, "nvs", "scopething.txt")) as f:
                for line in f:
                    k, _, v = line.rstrip("\n").partition("\t")
                    if k == "radio_addr":
                        return v
        except FileNotFoundError:
            pass
        return None

    def plug(self, name, target):
        """A USB port appears: a link in the harness's serial folder (what /dev/serial/by-id holds)."""
        path = os.path.join(self.serial, name)
        os.symlink(target, path)
        return path

    def _stop(self):
        for p in (self.fake, self.bus):
            if p:
                stop(p)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def __exit__(self, *exc):
        rcs = [h.close() for h in self.hs]  # all of them, each checked: the first that didn't quit cleanly counts
        self.rc = next((rc for rc in rcs if rc != 0), 0)
        self.output = "\n".join([h.log() for h in self.hs] + self.fake_out)
        self._stop()
        return False


# ---------------------------------------------------------------- the tests
def connect_first(env, h, pin=PIN, name="-"):
    h.cmd(f"configure 1 {pin} {name}")
    h.cmd("expect CONNECTED 40000 * MeshCore-Radio")


def frames_both_ways(env, h, via_write, via_notify):
    big = bytes(range(176)).hex()  # the largest frame MeshCore sends: must arrive whole
    for f in ("0102030405", big):
        n = len(env.state()["writes"])
        h.cmd(f"write {f}")
        s = env.wait(lambda s: len(s["writes"]) > n, "the radio to receive a write")
        w = s["writes"][n]
        check(w["hex"] == f, f"the radio received different bytes ({len(w['hex']) // 2} of {len(f) // 2})")
        check(w["via"] == via_write, f"written via {w['via']}, expected {via_write}")
    for f in ("0a0b0c", big):
        how = str(env.ctl.Notify(RADIO, f))
        check(how == via_notify, f"the radio notified via {how}, expected {via_notify}")
        h.cmd(f"frame {f} 5000")


def t_first_pairing(hp):
    """No radio saved: finds the MeshCore radio (not the louder speaker), pairs with the PIN through our
    own agent (never the default one), frames go both ways whole, and the radio's address is saved."""
    with Env(hp, {"radios": [radio(), SPEAKER_DEV], "powered": False}) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 15000 R_SCANNING Looking for your MeshCore radio...")
        h.cmd("expect STATUS 20000 R_CONNECTING Connecting to MeshCore-Radio...")
        h.cmd("expect STATUS 20000 R_PAIRING Pairing with MeshCore-Radio...")
        h.cmd("expect CONNECTED 20000 * MeshCore-Radio")
        frames_both_ways(env, h, "fd", "fd")
        s = env.state()
        check(s["passkeys"] == [{"addr": RADIO, "ok": True, "agent": "caller"}], f"passkey answers: {s['passkeys']}")
        check([r["capability"] for r in s["registrations"]] == ["KeyboardOnly"], f"agent registrations: {s['registrations']}")
        check(s["default_requests"] == 0, "asked to be the default agent")
        check(env.calls("SetPowered") == [["SetPowered", "", True]], f"adapter power: {env.calls('SetPowered')}")
        check(["SetDiscoveryFilter", "", {"Transport": "le"}] in s["calls"], "no LE scan filter")
        check(not env.calls("Pair", SPEAKER) and not env.calls("Connect", SPEAKER), "touched the speaker")
        check(env.saved_radio() == RADIO.lower(), f"radio_addr saved as {env.saved_radio()!r}")
    return env


def t_default_pin(hp):
    """PIN 0 in the settings means MeshCore's default, 123456."""
    with Env(hp, {"radios": [radio(pin=123456)], "powered": True}) as env:
        h = env.harness()
        connect_first(env, h, pin=0)
        check(env.state()["passkeys"][0]["ok"], "the default PIN wasn't used")
    env.pin = 123456
    return env


def t_wrong_pin(hp):
    """A wrong PIN when pairing a radio for the first time: R_ERROR asking for the PIN, after each try.
    MESHtop never removes a pairing from BlueZ by itself, however many tries fail."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()
        h.cmd("configure 1 111111 -")
        for i in range(3):
            h.cmd("expect STATUS 40000 R_ERROR Pairing with MeshCore-Radio failed: wrong PIN? Tap Change PIN")
        time.sleep(1)
        s = env.state()
        check(not env.calls("RemoveDevice"), "MESHtop removed a pairing by itself")
        check(len(s["passkeys"]) >= 3 and not any(p["ok"] for p in s["passkeys"]), f"passkey answers: {s['passkeys']}")
        check(env.saved_radio() is None, "a radio was saved without a connection")
    return env


def t_locked_to_saved(hp):
    """A saved radio is the only one connected to, though a louder lookalike is right there."""
    with Env(hp, {"radios": [radio(bonded=True), evil()], "powered": True}, saved=RADIO) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 15000 R_SCANNING Looking for your radio MeshCore-Radio (c0:ff:ee:00:00:01). To use a different radio, tap Forget radio")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check(env.calls("Connect", RADIO) and not env.calls("Pair", RADIO), "the paired radio wasn't simply connected")
        check(not env.calls("Pair", EVIL) and not env.calls("Connect", EVIL), "the lookalike was contacted")
    return env


def t_locked_never_falls_back(hp):
    """The saved radio is away and the lookalike is in range: nothing is connected, and the status says
    it is waiting for that radio and how to choose another."""
    with Env(hp, {"radios": [radio(bonded=True, in_range=False), evil()], "powered": True}, saved=RADIO) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 20000 R_SCANNING isn't in range yet. Is it on, and disconnected from the phone app? To use a different radio, tap Forget radio")
        h.cmd("quiet CONNECTED 17000")  # covers the next scan too (10 s later)
        check(len(env.calls("StartDiscovery")) >= 2, "only one scan happened in the window")
        check(not env.calls("Pair") and not env.calls("Connect"), f"a device was contacted: {env.calls('Pair') + env.calls('Connect')}")
        check(env.state()["passkeys"] == [], "a passkey was handed out")
    return env


def t_agent_scope(hp):
    """While our radio is being paired, the agent refuses: a PIN request that doesn't come from BlueZ, a
    PIN request for another device, and every other kind of request. The real request still works."""
    with Env(hp, {"radios": [radio(), evil(rssi=-90)], "powered": True, "pair_delay_ms": 4000}) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} Radio")  # the name filter picks ours
        s = env.wait(lambda s: s["pair_in_progress"] == RADIO, "pairing to start", 20)
        agent = s["agents"][0]
        try:  # someone else on the bus asks our agent for the PIN of the radio being paired
            env.conn.call_blocking(agent["sender"], agent["path"], "org.bluez.Agent1", "RequestPasskey", "o", [dbus.ObjectPath(dev_path(RADIO))])
            raise Fail("our agent answered a PIN request that didn't come from BlueZ")
        except dbus.DBusException as e:
            check(e.get_dbus_name() == "org.bluez.Error.Rejected", f"spoofed request got {e.get_dbus_name()}")
        for addr, method in [(EVIL, "RequestPasskey"), (RADIO, "RequestConfirmation"), (RADIO, "RequestAuthorization"),
                             (RADIO, "AuthorizeService"), (RADIO, "RequestPinCode"), (EVIL, "DisplayPasskey")]:
            ans = str(env.ctl.PokeAgent(addr, method))
            check(ans == "err:org.bluez.Error.Rejected", f"{method} for {addr}: {ans}")
        check(env.state()["pair_in_progress"] == RADIO, "the pokes outlasted the pairing window; the test proves nothing")
        h.cmd("expect CONNECTED 20000 * MeshCore-Radio")
        ans = str(env.ctl.PokeAgent(RADIO, "RequestPasskey"))  # pairing is over: not even our radio now
        check(ans == "err:org.bluez.Error.Rejected", f"RequestPasskey after pairing: {ans}")
        log = h.log()
        for want in ["refused RequestPasskey for /org/bluez/hci0/dev_C0_FF_EE_00_00_01: the request didn't come from BlueZ",
                     "refused RequestPasskey for /org/bluez/hci0/dev_C0_FF_EE_00_00_66: it isn't the radio we're pairing",
                     "refused RequestConfirmation for /org/bluez/hci0/dev_C0_FF_EE_00_00_01: MESHtop answers only PIN requests"]:
            check(want in log, f"no log line: {want}")
        check(env.state()["passkeys"] == [{"addr": RADIO, "ok": True, "agent": "caller"}], "the real pairing didn't get the PIN")
    return env


def t_remote_disconnect(hp):
    """The radio drops the link: BE_DISCONNECTED, then it is reconnected (as a paired radio) and works."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()
        connect_first(env, h)
        env.ctl.DropLink(RADIO)
        h.cmd("expect DISCONNECTED 5000 * the radio disconnected")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check(env.calls("Connect", RADIO), "reconnected without Connect")
        frames_both_ways(env, h, "fd", "fd")
    return env


def t_bluez_restart(hp):
    """bluetoothd goes away and comes back: BE_DISCONNECTED, a waiting status, then the agent is registered
    again with the new BlueZ, the adapter switched on again, and the radio reconnected. With Acquire*
    sockets their closing may be noticed first; without them, only BlueZ's name going away says so."""
    for acquire in (True, False):
        with Env(hp, {"radios": [radio()], "powered": False, "acquire": acquire}) as env:
            h = env.harness()
            connect_first(env, h)
            env.ctl.Restart(3000)
            h.cmd("expect DISCONNECTED 5000 * " + ("" if acquire else "Bluetooth stopped"))
            h.cmd("expect STATUS 5000 R_ERROR Bluetooth isn't running on this computer")
            h.cmd("expect CONNECTED 40000 * MeshCore-Radio")
            s = env.state()
            check([r["daemon"] for r in s["registrations"]] == [1, 2], f"agent registrations: {s['registrations']}")
            check(len(s["agents"]) == 1, "the agent isn't registered with the new BlueZ")
            check(env.calls("SetPowered") == [["SetPowered", "", True]] * 2, f"adapter power: {env.calls('SetPowered')}")
            frames_both_ways(env, h, "fd" if acquire else "WriteValue", "fd" if acquire else "value")
    return env


def t_fallback_path(hp):
    """No AcquireNotify/AcquireWrite (and a write-only RX, like MeshCore's ESP32 firmware): StartNotify and
    WriteValue("request") carry the frames instead, whole. When the link is dropped (Forget, here), the
    StartNotify session is ended too, so it can't look like another program listening to the radio."""
    with Env(hp, {"radios": [radio()], "powered": True, "acquire": False, "rx_flags": ["write"]}) as env:
        h = env.harness()
        connect_first(env, h)
        frames_both_ways(env, h, "WriteValue", "value")
        check(all(w["type"] == "request" for w in env.state()["writes"]), "a write wasn't type request")
        check(env.calls("StartNotify", RADIO), "StartNotify wasn't used")
        check(not env.calls("AcquireWrite"), "AcquireWrite tried on a characteristic without write-without-response")
        check(not env.calls("StopNotify"), "StopNotify while linked")
        h.cmd("forget")
        h.cmd("expect DISCONNECTED 5000 * forgotten")
        s = env.wait(lambda s: any(c[0] == "Disconnect" for c in s["calls"]), "the Disconnect", 5)
        mine = [c[0] for c in s["calls"] if c[0] in ("StopNotify", "Disconnect")]
        check(mine == ["StopNotify", "Disconnect"], f"StopNotify should come before the link goes: {mine}")
    return env


def t_small_mtu(hp):
    """AcquireWrite gives an MTU too small for a whole frame: the link lets the socket go and writes with
    WriteValue (BlueZ can do a long write), so no frame is cut or dropped. An MTU under 179 (176-byte
    frames + 3) is logged once a link, from either socket: the 176 that MeshCore's ESP32 firmware asks
    for, here on the notification socket, too."""
    with Env(hp, {"radios": [radio()], "powered": True, "write_mtu": 23}) as env:
        h = env.harness()
        connect_first(env, h)
        frames_both_ways(env, h, "WriteValue", "fd")
        check("too small to send a whole frame without a response" in h.log(), "no log line about the MTU")
        check(h.log().count("the link's MTU is 23: a notification carries at most 20 bytes") == 1, "no single warning about the MTU")
    with Env(hp, {"radios": [radio()], "powered": True, "notify_mtu": 176}) as env:
        h = env.harness()
        connect_first(env, h)
        check(h.log().count("the link's MTU is 176: a notification carries at most 173 bytes") == 1, "no single warning about the MTU")
    return env


def t_oversize(hp):
    """Frames bigger than MeshCore's 176 bytes are dropped whole, counted and logged, never cut short:
    from the radio (socket and Value paths) and to it. A badly typed Value is ignored. Frames after still work."""
    for acquire in (True, False):
        with Env(hp, {"radios": [radio()], "powered": True, "acquire": acquire, "rx_flags": ["write", "write-without-response"]}) as env:
            h = env.harness()
            connect_first(env, h)
            env.ctl.Notify(RADIO, "ab" * 200)
            h.cmd("quiet FRAME 1500")
            check(h.cmd("dropped") == "ok 1", "the oversized notification wasn't counted")
            check("dropped a 200-byte notification from the radio: bigger than a MeshCore frame (176)" in h.log(), "no log line for it")
            env.ctl.Notify(RADIO, "")  # an empty one: skipped, not counted, as a 0-length USB frame is
            h.cmd("quiet FRAME 1000")
            check(h.cmd("dropped") == "ok 1", "an empty notification was counted as a lost frame")
            check("ignored an empty notification from MeshCore-Radio" in h.log(), "no log line for the empty notification")
            n = len(env.state()["writes"])
            h.cmd("write " + "cd" * 177)
            check(h.cmd("dropped_out") == "ok 1", "the oversized write wasn't counted")
            check(h.cmd("dropped") == "ok 1", "the oversized write was counted as a frame from the radio")
            time.sleep(1)
            check(len(env.state()["writes"]) == n, "an oversized frame reached the radio")
            check("not sending a 177-byte frame: bigger than a MeshCore frame (176)" in h.log(), "no log line for the write")
            if not acquire:
                env.ctl.NotifyWrongType(RADIO)
                h.cmd("quiet FRAME 1000")
                check("ignored BlueZ's Value on" in h.log(), "the badly typed Value wasn't noted")
            frames_both_ways(env, h, "fd" if acquire else "WriteValue", "fd" if acquire else "value")
    return env


def t_forget(hp):
    """Forget: the link drops, radio_addr is removed, and BlueZ removes the radio (its bond with it)."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()
        connect_first(env, h)
        check(env.saved_radio() == RADIO.lower(), "nothing saved to forget")
        h.cmd("forget")
        h.cmd("expect DISCONNECTED 5000 * forgotten")
        env.wait(lambda s: any(c[0] == "RemoveDevice" and c[1] == RADIO for c in s["calls"]), "RemoveDevice")
        check(env.saved_radio() is None, "radio_addr is still saved")
        check(RADIO not in env.state()["bonded"], "the bond is still there")
    return env


def t_radio_off(hp):
    """Radio switched off: BE_DISCONNECTED, R_OFF "Radio off", BlueZ told to disconnect and our agent
    unregistered. Switched on again: reconnects."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()
        connect_first(env, h)
        h.cmd(f"configure 0 {PIN} -")
        h.cmd("expect DISCONNECTED 5000 * the radio was switched off")
        h.cmd("expect STATUS 5000 R_OFF Radio off")
        s = env.wait(lambda s: not s["connected"] and not s["agents"], "the disconnect and the agent's unregistration", 5)
        check(env.calls("Disconnect", RADIO), "BlueZ wasn't asked to disconnect")
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
    return env


def stop_answer(ans):
    """The harness's answer to stop: (True if the link code ended, how many ms stop() took)."""
    check(ans.startswith("ok stopped in ") or ans.startswith("ok still running after "), f"stop answered {ans!r}")
    return ans.startswith("ok stopped in "), int(ans.split()[-2])


def first_run_done(env, h):
    """Ends a test's first harness, before a second starts in the same Env (main() checks both again)."""
    check(h.close() == 0, "the first harness didn't quit cleanly")


def t_clean_stop(hp):
    """MESHtop quitting (systemd stopping or restarting it, the window closed, Ctrl+Q) closes the radio link
    first: BlueZ disconnects the radio and our agent is unregistered before stop() returns, so the next start
    finds the radio as usual, with no link left from before. With BlueZ not answering, the link code gives up
    at 3 s and stop() itself at its limit, so stopping never hangs. On USB, with the radio off, or with no
    system bus, it returns at once."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()
        connect_first(env, h)
        ended, ms = stop_answer(h.cmd("stop 4000"))
        check(ended and ms < 1000, f"linked: stop() ended={ended} after {ms} ms")
        s = env.state()  # at once: stop() returned only after BlueZ had answered
        check(env.calls("Disconnect", RADIO), "BlueZ wasn't asked to disconnect the radio")
        check(not s["connected"], f"the link is still up: {s['connected']}")
        check(not s["agents"], "our pairing agent is still registered")
        check("[ble] stopping: MESHtop is stopping" in h.log(), "no log line for the stop")
        h.cmd("expect DISCONNECTED 1000 * MESHtop is stopping")
        first_run_done(env, h)
        h = env.harness()  # the next start
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check(UNUSED not in h.log(), "the next start found a link left behind")
    with Env(hp, {"radios": [radio()], "powered": True, "disconnect_reply_ms": 10000}) as env:  # BlueZ not answering
        h = env.harness()
        connect_first(env, h)
        ended, first = stop_answer(h.cmd("stop 500"))
        check(not ended and 500 <= first < 1000, f"stop(500) ended={ended} after {first} ms")
        ended, ms = stop_answer(h.cmd("stop 4000"))
        check(ended and 2500 <= first + ms < 4000, f"stop() ended={ended} {first + ms} ms after it was asked")
        check(env.calls("Disconnect", RADIO), "BlueZ wasn't asked to disconnect the radio")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # USB
        p = Pty()
        h = env.harness(MESHTOP_RADIO=p.path)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd(f"expect CONNECTED 8000 * {p.path.rsplit('/', 1)[1]}")
        ended, ms = stop_answer(h.cmd("stop 4000"))
        check(ended and ms < 1000, f"on USB: stop() ended={ended} after {ms} ms")
        os.close(p.master)
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # the radio off (never configured)
        h = env.harness()
        ended, ms = stop_answer(h.cmd("stop 4000"))
        check(ended and ms < 1000, f"radio off: stop() ended={ended} after {ms} ms")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # no system bus: runBle's 5 s wait between tries
        h = env.harness(DBUS_SYSTEM_BUS_ADDRESS="unix:path=" + os.path.join(env.tmp, "no-bus"))
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 5000 R_ERROR Can't reach Bluetooth: the system message bus (D-Bus) isn't available")
        ended, ms = stop_answer(h.cmd("stop 4000"))
        check(ended and ms < 1000, f"no system bus: stop() ended={ended} after {ms} ms")
    return env


# what the log says about a link to the saved radio that no program on the computer is using
UNUSED = "BlueZ has a link up to MeshCore-Radio (c0:ff:ee:00:00:01) that no program on this computer is using: closing it"


def t_stale_link_at_start(hp):
    """BlueZ still has a link up to the saved radio when MESHtop starts, and nothing is listening to the radio:
    an earlier MESHtop was killed or crashed, or quit without closing it. A connected radio doesn't advertise,
    so no scan could hear it, and before this the status said "isn't in range yet" for as long as the link
    lasted (26 minutes, on a Pi). MESHtop says so once, asks BlueZ to disconnect it, scans as soon as BlueZ
    has answered (not before: the radio isn't advertising yet), and connects as usual, without pairing. A
    link to a radio that isn't the saved one is left alone (its address sorts first, so it is the first link
    found). Both ways in: the stand-in starting with the links up (and slow to disconnect), and a harness that
    leaves without stop() followed by a new one, as in the systemctl restart where this was found. And BlueZ
    restarting while the link is being closed: the old BlueZ's answer changes nothing, and the radio is
    found with the new one. (A link that a program is using: t_link_in_use.)"""
    stale = UNUSED
    other = "A0:FF:EE:00:00:66"
    cfg = {"radios": [radio(bonded=True, connected=True), evil(addr=other, bonded=True, connected=True)], "powered": True,
           "disconnect_reply_ms": 1500}
    with Env(hp, cfg, saved=RADIO) as env:
        check(sorted(env.state()["connected"]) == [other, RADIO], "the stand-in didn't start with both links up: this proves nothing")
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 9000 * MeshCore-Radio")  # well inside the 10 s the scan waits at most for BlueZ's answer
        log = h.log()
        check(log.count(stale) == 1, f"the old link was logged {log.count(stale)} times, not once")
        mine = [c[0] for c in env.state()["calls"] if c[1] == RADIO]
        check(mine[:2] == ["Disconnect", "Connect"], f"calls for the radio: {mine}")
        check("isn't in range yet" not in log, "a scan ran before BlueZ had closed the old link")
        check(not env.calls("Disconnect", other) and other in env.state()["connected"], "the other radio's link was touched")
        no_pairing_since(env, "a link from before")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()
        connect_first(env, h)
        first_run_done(env, h)  # quit: no stop(), as MESHtop before this fix, or killed
        check(env.state()["connected"] == [RADIO], "the link didn't outlive the harness: this proves nothing")
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check(h.log().count(stale) == 1, "no single log line about the old link")
        check(len(env.calls("Pair", RADIO)) == 1, f"paired again: {env.calls('Pair')}")
    with Env(hp, {"radios": [radio(bonded=True, connected=True)], "powered": True, "disconnect_reply_ms": 3000}, saved=RADIO) as env:
        h = env.harness()  # BlueZ restarts while closing the old link: the old BlueZ's answer is no news
        h.cmd(f"configure 1 {PIN} -")
        env.wait(lambda s: env.calls("Disconnect", RADIO), "the old link's Disconnect", 15)
        env.ctl.Restart(500)  # which ends every link
        h.cmd("expect CONNECTED 15000 * MeshCore-Radio")
        check("didn't close that link" not in h.log(), "the old BlueZ's answer was taken for the new one's")
    return env


def t_link_in_use(hp):
    """Another program on this computer has the saved radio (here a second MESHtop): BlueZ has a link up and
    shows that program listening, by AcquireNotify (NotifyAcquired, as MESHtop does) or by StartNotify
    (Notifying). The link is left alone, said once in the log, and the status says what to do, though it is
    looked at again every 5 s; frames still reach that program. Then that program goes:
      - it dies (killed, a crash): its link stays up in BlueZ with nobody listening, so it is closed, and
        the radio is ours, however that program was listening;
      - it closes its link (MESHtop stopping): the radio is ours, with nothing for us to close.
    As seen on a Pi (BlueZ 5.82, T1000-E): a live MESHtop link is Connected with NotifyAcquired true and
    Notifying false; after kill -9, still Connected, with both false."""
    alone = "MeshCore-Radio (c0:ff:ee:00:00:01) is connected to another program on this computer: leaving it alone"
    held = "Your radio MeshCore-Radio (c0:ff:ee:00:00:01) is connected to another program on this computer. Close that program"
    for acquire, other in ((True, "dies"), (False, "dies"), (True, "stops")):
        what = f"{'AcquireNotify' if acquire else 'StartNotify'}, the other program {other}"
        with Env(hp, {"radios": [radio(bonded=True)], "powered": True, "acquire": acquire}, saved=RADIO) as env:
            a = env.harness()
            connect_first(env, a)
            check(env.state()["listening"].get(RADIO) == [acquire, not acquire], f"{what}: BlueZ shows {env.state()['listening']}")
            b = env.harness()
            b.cmd(f"configure 1 {PIN} -")
            b.cmd("expect STATUS 15000 R_ERROR " + held)
            looks = env.state()["listings"]  # A, linked, lists nothing: these are B's
            b.cmd("quiet CONNECTED 7000")  # past its next look, 5 s on
            looks = env.state()["listings"] - looks
            check(1 <= looks <= 2, f"{what}: B looked at the link {looks} times in 7 s, not every 5 s")
            log = b.log()
            check(log.count(alone) == 1, f"{what}: the link left alone was logged {log.count(alone)} times, not once")
            check(log.count("event STATUS R_ERROR " + held) == 1, f"{what}: the status was posted again at each look")
            check("isn't in range yet" not in log, f"{what}: B scanned for a radio it knew was connected")
            check(not env.calls("Disconnect") and env.state()["connected"] == [RADIO], f"{what}: B touched A's link")
            env.ctl.Notify(RADIO, "0a0b0c")
            a.cmd("frame 0a0b0c 5000")  # A still has the radio
            if other == "dies":
                a.cmd("quit")
                env.wait(lambda s: s["listening"].get(RADIO) == [False, False], f"{what}: BlueZ to see A gone", 5)
                check(env.state()["connected"] == [RADIO], f"{what}: A's link didn't outlive A: this proves nothing")
                b.cmd("expect CONNECTED 15000 * MeshCore-Radio")
                check(b.log().count(UNUSED) == 1, f"{what}: no single log line closing A's link")
                check(len(env.calls("Disconnect", RADIO)) == 1, f"{what}: Disconnect: {env.calls('Disconnect')}")
            else:
                n = env.state()["listings"]
                env.wait(lambda s: s["listings"] > n, f"{what}: B's next look", 7)  # A stops just after it: B's next is 5 s away
                ended, _ = stop_answer(a.cmd("stop 4000"))
                check(ended, f"{what}: A didn't stop")
                b.cmd("expect CONNECTED 3500 * MeshCore-Radio")  # at once, not at B's next look
                check("the other program's link to MeshCore-Radio (c0:ff:ee:00:00:01) is down: looking for the radio" in b.log(),
                      f"{what}: no log line for A letting go")
                check(UNUSED not in b.log() and len(env.calls("Disconnect", RADIO)) == 1, f"{what}: B closed a link (only A's own Disconnect expected)")
            no_pairing_since(env, what)
            env.ctl.Notify(RADIO, "0d0e0f")
            b.cmd("frame 0d0e0f 5000")  # and now B has it
    return env


def t_link_check_overtaken(hp):
    """BlueZ is slow to answer the look at another program's link, and meanwhile the adapter goes away, or
    the user taps Forget radio: the late answer describes a link that is gone or no longer ours to wait
    for, and changes nothing (no "connected to another program" status or log line)."""
    for what in ("the adapter went away", "Forget radio"):
        with Env(hp, {"radios": [radio(bonded=True)], "powered": True, "objects_delay_ms": 1500}, saved=RADIO) as env:
            a = env.harness()
            connect_first(env, a)
            n = env.state()["listings"]
            b = env.harness()
            b.cmd(f"configure 1 {PIN} -")
            env.wait(lambda s: s["listings"] >= n + 2, f"{what}: B's look at the link", 20)  # its adapter listing, then the look
            if what == "Forget radio":
                b.cmd("forget")
                b.cmd("expect STATUS 10000 R_SCANNING Looking for your MeshCore radio...")
            else:
                env.ctl.RemoveAdapter()
                b.cmd("expect STATUS 5000 R_ERROR No Bluetooth adapter")
                b.cmd("quiet STATUS 3000")  # the late answer came meanwhile
            check("connected to another program" not in b.log(), f"{what}: the late answer was acted on")
    return env


def t_adapter_comes_and_goes(hp):
    """No adapter: "No Bluetooth adapter", checked again until one appears; then it pairs. The adapter
    going away: BE_DISCONNECTED and the same status."""
    with Env(hp, {"radios": [radio()], "powered": True, "adapter": False}) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 10000 R_ERROR No Bluetooth adapter")
        env.ctl.AddAdapter()
        h.cmd("expect CONNECTED 40000 * MeshCore-Radio")
        env.ctl.RemoveAdapter()
        h.cmd("expect DISCONNECTED 5000 * ")
        h.cmd("expect STATUS 5000 R_ERROR No Bluetooth adapter")
    return env


def t_long_uptime(hp):
    """As if MESHtop had been running for weeks: millis() past 2^31 (24.8 days), and millis() wrapping
    to 0 (49.7 days) in the middle of scanning and pairing. The link still starts, connects, carries
    frames, and comes back after the radio is switched off and on."""
    for start in (0x80000000 + 1000, 0xFFFFFFFF - 6000):
        with Env(hp, {"radios": [radio()], "powered": True}) as env:
            h = env.harness(HARNESS_MILLIS_START=str(start))
            h.cmd(f"configure 1 {PIN} -")
            h.cmd("expect STATUS 10000 R_SCANNING Looking for your MeshCore radio...")
            h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
            frames_both_ways(env, h, "fd", "fd")
            h.cmd(f"configure 0 {PIN} -")
            h.cmd("expect STATUS 5000 R_OFF Radio off")
            h.cmd(f"configure 1 {PIN} -")
            h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
    return env


# A radio whose end of the pairing is gone (reset, reflashed), or another device using its address: it
# refuses the key BlueZ kept. These tests are why MESHtop never pairs a saved radio again by itself.
AGAIN = "Tap Forget radio to pair it again (or Change PIN, if the radio's PIN changed)."
REFUSED = "MeshCore-Radio no longer accepts this panel's pairing (was it reset or reflashed?). " + AGAIN
UNPAIRED = "MeshCore-Radio isn't paired with this computer any more. " + AGAIN


def no_pairing_since(env, what):
    s = env.state()
    check(not env.calls("Pair"), f"{what}: Pair was called: {env.calls('Pair')}")
    check(s["passkeys"] == [], f"{what}: a passkey was handed out")
    check(not env.calls("RemoveDevice"), f"{what}: a pairing was removed")


def t_impostor_on_saved_address(hp):
    """Something at the saved radio's address that doesn't have our key (an impostor; a reset radio looks
    the same). However BlueZ reports it (Disconnected(Authentication) before or after Connected goes
    false, or NotAuthorized from the notification calls), the status says what to do, Connect() alone is
    tried again with a pause, and nothing is ever paired: the impostor, which takes any PIN, never gets
    one. With a BlueZ too old to send Disconnected, nothing can tell it apart from a radio out of reach,
    and the same holds: retried, never paired."""
    cases = [("signal first", {"auth_signal_first": True}, {}),
             ("signal last", {"auth_signal_first": False}, {}),
             ("notify refused", {}, {"key_ok": True, "notify_error": "NotAuthorized"}),
             ("no signal (old BlueZ)", {"disconnected_signal": False}, {})]
    for what, cfg, kw in cases:
        r = radio(bonded=True, key_ok=False, pin=None)
        r.update(kw)
        with Env(hp, dict({"radios": [r], "powered": True}, **cfg), saved=RADIO) as env:
            h = env.harness()
            h.cmd(f"configure 1 {PIN} -")
            if cfg.get("disconnected_signal", True):
                h.cmd("expect STATUS 20000 R_ERROR " + REFUSED)
                check("refused our pairing key" in h.log(), f"{what}: no log line")
            else:
                h.cmd("expect STATUS 20000 R_ERROR Couldn't connect to MeshCore-Radio, retrying...")
            env.wait(lambda s: len([c for c in s["calls"] if c[0] == "Connect"]) >= 2, f"{what}: Connect to be tried again", 20)
            h.cmd("quiet CONNECTED 1000")
            no_pairing_since(env, what)
            check(env.saved_radio() == RADIO.lower(), f"{what}: the saved radio changed")
    return env


def t_saved_radio_unpaired(hp):
    """The saved radio is there but BlueZ has no pairing for it (removed outside MESHtop): the status
    says what to do, and it isn't paired again until the user says so. The scans go on meanwhile."""
    with Env(hp, {"radios": [radio(bonded=False)], "powered": True}, saved=RADIO) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 20000 R_ERROR " + UNPAIRED)
        env.wait(lambda s: len([c for c in s["calls"] if c[0] == "StartDiscovery"]) >= 2, "another scan", 20)
        h.cmd("quiet CONNECTED 1000")
        no_pairing_since(env, "unpaired")
        check(not env.calls("Connect"), "Connect was tried without a pairing")
    return env


def t_lost_bond_new_pin(hp):
    """A radio refusing our key, then Change PIN: the go-ahead to pair again, once. MESHtop starting with
    a PIN is not a change, nor is the same PIN typed again. A new but wrong PIN: the old pairing is
    removed and Pair() tried once, then nothing more until the next change. The right PIN then pairs,
    connects, and is saved."""
    with Env(hp, {"radios": [radio(bonded=True, key_ok=False)], "powered": True}, saved=RADIO) as env:
        h = env.harness()
        h.cmd("configure 1 111111 -")  # MESHtop starting: its saved PIN, not a change
        h.cmd("expect STATUS 20000 R_ERROR " + REFUSED)
        no_pairing_since(env, "before the new PIN")
        refusals = len(env.calls("KeyRefused"))
        h.cmd("configure 1 111111 -")  # the same PIN typed again: no change
        env.wait(lambda s: len([c for c in s["calls"] if c[0] == "KeyRefused"]) > refusals, "the next try", 30)
        h.cmd("quiet CONNECTED 3000")
        no_pairing_since(env, "after the same PIN typed again")
        h.cmd("configure 1 222222 -")  # Change PIN: a new PIN, but not the radio's
        h.cmd("expect STATUS 30000 R_ERROR Pairing with MeshCore-Radio failed: wrong PIN? Tap Change PIN")
        check(len(env.calls("RemoveDevice", RADIO)) == 1, f"RemoveDevice: {env.calls('RemoveDevice')}")
        check(len(env.calls("Pair", RADIO)) == 1, f"Pair: {env.calls('Pair')}")
        scans = len(env.calls("StartDiscovery"))
        env.wait(lambda s: len([c for c in s["calls"] if c[0] == "StartDiscovery"]) >= scans + 2, "more scans after the failed pairing", 30)
        check(len(env.calls("Pair", RADIO)) == 1, "paired again without a new go-ahead")
        h.cmd(f"configure 1 {PIN} -")  # Change PIN again, to the right one
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check(len(env.calls("Pair", RADIO)) == 2 and len(env.calls("RemoveDevice")) == 1,
              f"Pair {len(env.calls('Pair'))}, RemoveDevice {len(env.calls('RemoveDevice'))}")
        check([p["ok"] for p in env.state()["passkeys"]] == [False, True], f"passkeys: {env.state()['passkeys']}")
        check(env.saved_radio() == RADIO.lower(), "the radio isn't saved")
    return env


def t_lost_bond_forget(hp):
    """A radio refusing our key, then Forget radio: its pairing is removed, and the next radio found is
    paired, once, as a first pairing: here the same radio, which then connects and is saved again."""
    with Env(hp, {"radios": [radio(bonded=True, key_ok=False)], "powered": True}, saved=RADIO) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 20000 R_ERROR " + REFUSED)
        no_pairing_since(env, "before Forget")
        h.cmd("forget")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check(len(env.calls("RemoveDevice", RADIO)) == 1, f"RemoveDevice: {env.calls('RemoveDevice')}")
        check(len(env.calls("Pair", RADIO)) == 1, f"Pair: {env.calls('Pair')}")
        check(env.state()["passkeys"] == [{"addr": RADIO, "ok": True, "agent": "caller"}], f"passkeys: {env.state()['passkeys']}")
        check(env.saved_radio() == RADIO.lower(), "the radio isn't saved again")
    return env


def t_new_pin_runs_out(hp):
    """Change PIN while the saved radio is away: the go-ahead lasts 10 minutes (here 3 s), and is dropped,
    with a log line, if nothing used it. What turns up at the radio's address after that (here something
    refusing our key and taking any PIN) is never paired and never given the PIN."""
    with Env(hp, {"radios": [radio(bonded=True, key_ok=False, pin=None, in_range=False)], "powered": True}, saved=RADIO) as env:
        h = env.harness(HARNESS_REPAIR_WINDOW_MS="3000")
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 20000 R_SCANNING isn't in range yet")
        h.cmd("configure 1 222222 -")  # Change PIN, with the radio away
        time.sleep(4.5)  # past the 3 s
        env.ctl.SetInRange(RADIO, True)
        h.cmd("expect STATUS 40000 R_ERROR " + REFUSED)
        env.wait(lambda s: len([c for c in s["calls"] if c[0] == "Connect"]) >= 2, "Connect to be tried again", 20)
        h.cmd("quiet CONNECTED 1000")
        no_pairing_since(env, "after the go-ahead ran out")
        log = h.log()
        check("a new PIN: the next try may pair the radio again, once, within 3 s" in log, "no log line for the go-ahead")
        check("the go-ahead to pair again (the new PIN) is " in log and "old and unused: dropped" in log, "no log line for it running out")
    return env


def t_new_pin_on_usb(hp):
    """A new PIN typed while the link is on USB isn't a go-ahead for the Bluetooth radio used after it:
    what answers at the saved radio's address, refusing our key and taking any PIN, is still never paired."""
    with Env(hp, {"radios": [radio(bonded=True, key_ok=False, pin=None)], "powered": True}, saved=RADIO) as env:
        p = Pty()
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} {p.path}")  # the radio name is a USB port: USB
        h.cmd(f"expect CONNECTED 8000 * {p.path.rsplit('/', 1)[1]}")
        h.cmd(f"configure 1 222222 {p.path}")  # Change PIN, on USB
        h.cmd("configure 1 222222 -")  # no port named any more: the saved Bluetooth radio
        h.cmd("expect DISCONNECTED 5000 * starting over")
        h.cmd("expect STATUS 30000 R_ERROR " + REFUSED)
        env.wait(lambda s: len([c for c in s["calls"] if c[0] == "Connect"]) >= 2, "Connect to be tried again", 20)
        h.cmd("quiet CONNECTED 1000")
        no_pairing_since(env, "after a PIN change on USB")
        check("the PIN changed while on USB: not a go-ahead to pair a Bluetooth radio again" in h.log(), "no log line for it")
        os.close(p.master)
    return env


def t_held_status_returns(hp):
    """What to do ("Tap Forget radio ...") stays on screen while it waits for the user. An error line
    replaces it while BlueZ is down; once BlueZ is back, it is shown again, though the radio is away now
    and no new try would say it."""
    with Env(hp, {"radios": [radio(bonded=True, key_ok=False)], "powered": True}, saved=RADIO) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 20000 R_ERROR " + REFUSED)
        env.ctl.SetInRange(RADIO, False)
        refusals = len(env.calls("KeyRefused"))
        env.ctl.Restart(2000)
        h.cmd("expect STATUS 5000 R_ERROR Bluetooth isn't running on this computer")
        h.cmd("expect STATUS 15000 R_ERROR " + REFUSED)
        check(len(env.calls("KeyRefused")) == refusals, "the radio was tried again: that, not the fix, showed the text")
        h.cmd("quiet CONNECTED 1000")
        no_pairing_since(env, "held")
    return env


def t_adapter_switched_off(hp):
    """The adapter is switched off under a connected radio, BlueZ saying so twice: the link drops, the
    adapter is switched back on and the radio reconnected, and the log says so once. A second switch-off
    is logged again. (No Acquire* sockets: their closing could be noticed before the Powered signal.)"""
    with Env(hp, {"radios": [radio()], "powered": True, "acquire": False}) as env:
        h = env.harness()
        connect_first(env, h)
        for n in (1, 2):
            env.ctl.PowerOff(2 if n == 1 else 1)
            h.cmd("expect DISCONNECTED 5000 * Bluetooth was switched off")
            h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
            said = h.log().count("the Bluetooth adapter was switched off")
            check(said == n, f"after switch-off {n}, the log said so {said} times")
        check(env.calls("SetPowered") == [["SetPowered", "", True]] * 2, f"adapter power: {env.calls('SetPowered')}")
    return env


def t_bluez_faults(hp):
    """BlueZ refuses to list its objects twice, and our pairing agent three times: a status says so, each
    is tried again, each error is logged once (not every 5 s) with a line when it clears, and the radio
    then pairs. Before, one refused listing at the start stalled the link for good."""
    with Env(hp, {"radios": [radio()], "powered": True, "fail": {"GetManagedObjects": 2, "RegisterAgent": 3}}) as env:
        h = env.harness()
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 40000 * MeshCore-Radio")
        log = h.log()
        check("event STATUS R_ERROR Can't read Bluetooth's devices (permission?), retrying" in log, "no status about the listing")
        check(log.count("couldn't list BlueZ's objects: org.freedesktop.DBus.Error.AccessDenied") == 1, "the listing error wasn't logged exactly once")
        check("BlueZ's objects can be listed again" in log, "no line when the listing worked again")
        check(log.count("BlueZ didn't take our pairing agent (org.bluez.Error.Failed)") == 1, "the agent error wasn't logged exactly once")
        refused = [c[0] for c in env.state()["calls"] if c[2] == "refused"]
        check(refused.count("GetManagedObjects") == 2 and refused.count("RegisterAgent") == 3, f"refusals: {refused}")
    return env


def t_rfkill(hp):
    """The adapter won't switch on. If rfkill blocks Bluetooth, the status says which block and what to do;
    if not, the general text. rfkill is only read (a blocked Wi-Fi switch doesn't count): once the user
    unblocks it, the link comes up by itself."""
    cases = [("soft", "1", "0", "Bluetooth is turned off on this computer (rfkill soft block). Run: sudo rfkill unblock bluetooth"),
             ("hard", "0", "1", "Bluetooth is blocked by a hardware switch on this computer (rfkill hard block)"),
             ("none", None, None, "The Bluetooth adapter is off and couldn't be switched on (is it blocked?)")]
    for what, soft, hard, text in cases:
        with Env(hp, {"radios": [radio()], "powered": False, "power_error": "Failed"}) as env:
            switches = {"rfkill0": {"type": "wlan", "soft": "1", "hard": "0"}}
            if soft:
                switches["rfkill1"] = {"type": "bluetooth", "soft": soft, "hard": hard}
            for dev, files in switches.items():
                os.makedirs(os.path.join(env.rfkill, dev))
                for k, v in files.items():
                    with open(os.path.join(env.rfkill, dev, k), "w") as f:
                        f.write(v + "\n")
            h = env.harness()
            h.cmd(f"configure 1 {PIN} -")
            h.cmd("expect STATUS 10000 R_ERROR " + text)
            h.cmd("expect STATUS 10000 R_ERROR " + text)  # tried again, still blocked
            check(h.log().count("couldn't switch the Bluetooth adapter on") == 1, "the failure wasn't logged exactly once")
            for dev, files in switches.items():
                for k, v in files.items():
                    with open(os.path.join(env.rfkill, dev, k)) as f:
                        check(f.read() == v + "\n", f"{dev}/{k} was changed")
            if what == "soft":  # the user unblocks it
                with open(os.path.join(env.rfkill, "rfkill1", "soft"), "w") as f:
                    f.write("0\n")
                env.ctl.SetPowerError("")
                h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
    return env


def answer(p):
    """The pretend USB radio says something in MeshCore's framing."""
    os.write(p.master, b">" + bytes([3, 0]) + bytes.fromhex("0d0e0f"))


def t_usb_auto(hp):
    """Nothing forcing a link: a found USB port is kept only if it answers like a MeshCore radio within
    10 s. A silent one (a GPS, a Bluetooth radio charging) is hung up on and skipped, and Bluetooth is
    used; so is a port that can't be opened twice, 2 s apart. A port that answers stays. A radio plugged in while Bluetooth looks for a first radio is
    tried. A saved Bluetooth radio is kept over any USB port."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # silent: back to Bluetooth, and it pairs
        p = Pty()
        port = env.plug("usb-Silent_GPS-if00", p.path)
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 8000 * Silent_GPS")
        h.cmd("expect DISCONNECTED 15000 * no answer from Silent_GPS")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        log = h.log()
        check(f"not using {port} (no MeshCore reply in 10 s) until it is unplugged" in log, "no log line skipping the port")
        check("[radio] using Bluetooth (the USB ports here aren't MeshCore radios)" in log, "no log line for the choice")
        check(log.count("event STATUS R_CONNECTING Opening Silent_GPS...") == 1, "the silent port was tried again")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # can't be opened, twice 2 s apart: Bluetooth
        locked = os.path.join(env.serial, "usb-Locked-if00")
        open(locked, "w").close()
        os.chmod(locked, 0)
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        log = h.log()
        check(f"not using {locked} (can't open it) until it is unplugged" in log, "no log line skipping the port")
        check(f"trying {locked} again in 2 s before skipping it" in log, "no log line for the second try")
        check(log.count("event STATUS R_ERROR Can't open the radio") == 2, "not tried exactly twice")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # it answers: USB, and it stays
        p = Pty()
        env.plug("usb-Heltec-if00", p.path)
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 8000 * Heltec")
        answer(p)
        h.cmd("frame 0d0e0f 5000")
        h.cmd("quiet DISCONNECTED 12000")
        check("[radio] using USB (found " in h.log(), "no log line for the choice")
        check(not env.calls("StartDiscovery"), "Bluetooth ran too")
    with Env(hp, {"radios": [radio(in_range=False)], "powered": True}) as env:  # plugged in while Bluetooth looks
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 15000 R_SCANNING Looking for your MeshCore radio...")
        p = Pty()
        env.plug("usb-Heltec-if00", p.path)
        h.cmd("expect CONNECTED 12000 * Heltec")
        answer(p)
        h.cmd("frame 0d0e0f 5000")
        check("[ble] stopping: a USB radio was plugged in" in h.log(), "no log line for the switch")
    with Env(hp, {"radios": [radio(bonded=True)], "powered": True}, saved=RADIO) as env:  # a saved Bluetooth radio wins
        p = Pty()
        env.plug("usb-Heltec-if00", p.path)
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 30000 * MeshCore-Radio")
        check("[radio] using Bluetooth (a Bluetooth radio is paired)" in h.log(), "no log line for the choice")
        check("Opening Heltec" not in h.log(), "the USB port was opened")
    return env


def t_usb_just_plugged_in(hp):
    """A found USB port that can't be opened at first, as just after it is plugged in, before udev gives it
    its group: tried again 2 s later, and kept when it opens and answers. Not skipped on one failure."""
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        p = Pty()
        mode = os.stat(p.path).st_mode & 0o7777
        os.chmod(p.path, 0)
        env.plug("usb-Heltec-if00", p.path)
        h = env.harness(MESHTOP_RADIO=None)
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 8000 R_ERROR Can't open the radio: no permission to open")
        os.chmod(p.path, mode)  # udev catches up
        h.cmd("expect CONNECTED 8000 * Heltec")
        answer(p)
        h.cmd("frame 0d0e0f 5000")
        check("not using" not in h.log(), "the port was skipped after one failed open")
        check(not env.calls("StartDiscovery"), "Bluetooth ran meanwhile")
    return env


class Pty:
    """A pretend USB radio: the harness opens the pty's /dev/pts path as its serial port."""

    def __init__(self):
        self.master, slave = pty.openpty()
        tty.setraw(self.master)
        self.path = os.ttyname(slave)
        os.close(slave)

    def read(self, n, timeout=5):
        end, buf = time.time() + timeout, b""
        os.set_blocking(self.master, False)
        while len(buf) < n and time.time() < end:
            try:
                buf += os.read(self.master, n - len(buf))
            except BlockingIOError:
                time.sleep(0.02)
        return buf


def t_transport_choice(hp):
    """USB when MESHTOP_RADIO is a /dev path or the radio name is one (same framing as before: '<' + length
    + bytes out, '>' frames in); Bluetooth when MESHTOP_RADIO=ble, and when nothing is plugged in."""
    for how in ("env", "setting"):
        with Env(hp, {"radios": [radio()], "powered": True}) as env:
            p = Pty()
            name = p.path.rsplit("/", 1)[1]
            h = env.harness(MESHTOP_RADIO=p.path if how == "env" else None)
            h.cmd(f"configure 1 {PIN} {p.path if how == 'setting' else '-'}")
            h.cmd(f"expect STATUS 5000 R_CONNECTING Opening {name}...")
            h.cmd(f"expect CONNECTED 8000 * {name}")
            why = f"MESHTOP_RADIO={p.path}" if how == "env" else f"the radio name setting is {p.path}"
            check(f"[radio] using USB ({why})" in h.log(), "no log line saying USB was chosen and why")
            os.write(p.master, b"noise>" + bytes([3, 0]) + bytes.fromhex("0d0e0f"))
            h.cmd("frame 0d0e0f 5000")
            h.cmd("write 112233")
            check(p.read(6) == b"<" + bytes([3, 0]) + bytes.fromhex("112233"), "the USB framing changed")
            check(not env.calls("StartDiscovery") and not env.state()["registrations"], "Bluetooth ran too")
            os.close(p.master)
            h.cmd("expect DISCONNECTED 5000 * unplugged")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:  # serial: the first port found, kept answer or not
        p = Pty()
        env.plug("usb-Silent_Thing-if00", p.path)
        h = env.harness(MESHTOP_RADIO="Serial")
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect CONNECTED 8000 * Silent_Thing")
        h.cmd("quiet DISCONNECTED 13000")  # past the 10 s a found port gets
        check("[radio] using USB (MESHTOP_RADIO=Serial)" in h.log(), "no log line saying USB was chosen and why")
        check("no answer from" in h.log(), "no warning that the port is silent")
    with Env(hp, {"radios": [radio()], "powered": True}) as env:
        h = env.harness()  # MESHTOP_RADIO=ble
        h.cmd(f"configure 1 {PIN} -")
        h.cmd("expect STATUS 15000 R_SCANNING Looking for your MeshCore radio...")
        check("[radio] using Bluetooth (MESHTOP_RADIO=ble)" in h.log(), "no log line saying Bluetooth was chosen and why")
    for value in (None, "bluetooth"):  # automatic, nothing plugged in; and a value that isn't one: logged, then automatic
        with Env(hp, {"radios": [radio()], "powered": True}) as env:
            h = env.harness(MESHTOP_RADIO=value)
            connect_first(env, h)
            check("[radio] using Bluetooth (no USB radio plugged in)" in h.log(), "no log line for the automatic choice")
            said = h.log().count("ignoring MESHTOP_RADIO=bluetooth: it can be ble, serial or a /dev/ path")
            check(said == (1 if value else 0), f"the bad MESHTOP_RADIO was mentioned {said} times")
    return env


TESTS = [t_first_pairing, t_default_pin, t_wrong_pin, t_locked_to_saved, t_locked_never_falls_back, t_agent_scope, t_remote_disconnect,
         t_bluez_restart, t_fallback_path, t_small_mtu, t_oversize, t_forget, t_radio_off, t_clean_stop, t_stale_link_at_start,
         t_link_in_use, t_link_check_overtaken, t_adapter_comes_and_goes, t_long_uptime,
         t_transport_choice, t_impostor_on_saved_address, t_saved_radio_unpaired, t_lost_bond_new_pin, t_lost_bond_forget,
         t_new_pin_runs_out, t_new_pin_on_usb, t_held_status_returns, t_adapter_switched_off, t_bluez_faults, t_usb_auto, t_usb_just_plugged_in, t_rfkill]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    hp = os.path.abspath(sys.argv[1])
    only = set(sys.argv[2:])
    if not shutil.which("dbus-daemon"):
        sys.exit("run_ble_tests.py needs dbus-daemon (apt install dbus-daemon)")
    # The leak check's own check: it must find the PIN when it is there.
    leaks = lambda text, pin: str(pin) in text
    check(leaks(f"x{PIN}y", PIN) and not leaks("x48291y", PIN), "the PIN search doesn't work")
    # The cleanup's own check: a start that fails half way (here the stand-in BlueZ dies on a radio with
    # no address) leaves nothing behind, and the leftover check sees what it is meant to.
    try:
        with Env(hp, {"radios": [{"name": "no address"}]}):
            pass
        sys.exit("the cleanup check's broken start started")
    except Fail as e:
        check("didn't start" in str(e), f"the cleanup check failed differently: {e}")
    check(not leftovers(), f"a failed start left these behind: {leftovers()}")
    probe = start(["sleep", "30"])
    check(any(str(probe.pid) in l for l in leftovers()), "the leftover check can't see a running process")
    stop(probe)
    check(not leftovers(), f"stop() left these behind: {leftovers()}")
    failed = 0
    for t in TESTS:
        name = t.__name__[2:]
        if only and name not in only:
            continue
        t0 = time.time()
        OPENED.clear()
        try:
            pin = getattr(t(hp), "pin", PIN)
            check(OPENED, "the test started nothing")
            for env in OPENED:  # every harness this test ran, not only the last
                check(env.rc == 0, f"a harness exited with {env.rc}")
                check(not leaks(env.output, pin), "the PIN appears in the output")
            print(f"PASS {name} ({time.time() - t0:.0f} s)")
        except Exception as e:  # a test that crashed is a failed test
            failed += 1
            print(f"FAIL {name}: {type(e).__name__ + ': ' if not isinstance(e, Fail) else ''}{e}")
            if os.environ.get("BLE_TEST_VERBOSE"):
                for env in OPENED:
                    print("\n".join("    " + l for l in env.output.splitlines()[-80:]))
        sys.stdout.flush()
    total = len([t for t in TESTS if not only or t.__name__[2:] in only])
    print(f"{total - failed} of {total} passed")
    left = leftovers()
    print(f"{len(GROUPS)} processes started, {len(FOLDERS)} test folders made; left behind: {left or 'nothing'}")
    return 1 if failed or left else 0


if __name__ == "__main__":
    sys.exit(main())
