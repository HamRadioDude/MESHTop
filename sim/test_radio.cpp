// Radio-side tests: the companion protocol code (core/companion.cpp) against a pretend MeshCore radio.
// Covers the duplicate-channel causes found in 3.1.16: names that differ only in capitals, a lost "OK"
// from the radio, a slot that reads back empty, and repeats heard for a channel held twice.
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "core/companion.h"
#include "core/sha256.h"

using namespace st;
static int fails = 0;
static void check(bool ok, const char *what) {
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  fails += !ok;
}

static int64_t T = 1794800000000LL;

struct FakeRadio {
  static const int SLOTS = 8;
  std::string name[SLOTS];
  uint8_t key[SLOTS][16] = {};
  bool oldFirmware = false;  // before 1.14: no path hash mode
  uint8_t hashMode = 0;
  bool dropNextOk = false;  // the radio saves the channel but its "OK" never arrives
  std::string scopeName;    // the default scope (firmware 1.15+)
  uint8_t scopeKey[16] = {};
  int scopeSets = 0;
  int contactCount = 0, msPerContact = 0;  // a contact list that takes time to arrive over Bluetooth (issue #26)
  std::deque<std::vector<uint8_t>> toRadio;
  Companion *c = nullptr;

  void reply(std::vector<uint8_t> f) { c->frame(f.data(), f.size()); }
  void handle(const std::vector<uint8_t> &f) {
    switch (f[0]) {
      case 22: {  // device query
        std::vector<uint8_t> r(oldFirmware ? 80 : 82, 0);
        r[0] = 13, r[1] = oldFirmware ? 8 : 10, r[3] = SLOTS;
        if (!oldFirmware) r[81] = hashMode;
        reply(r);
        break;
      }
      case 1: {  // app start -> self info
        std::vector<uint8_t> r(58, 0);
        r[0] = 5;
        const char *me = "DUDE-OTM";
        r.insert(r.end(), me, me + strlen(me));
        reply(r);
        break;
      }
      case 4:
        reply({2});
        for (int i = 0; i < contactCount; i++) {
          T += msPerContact;
          c->tick();  // the panel's loop runs while the list arrives
          std::vector<uint8_t> r(1 + 32 + 3 + 64 + 32 + 12, 0);
          r[0] = 3;
          r[1] = (uint8_t)(i >> 8), r[2] = (uint8_t)i, r[3] = 0xC0;  // a key of its own
          r[33] = 1, r[35] = 0xFF;                                     // a person, no route
          snprintf((char *)&r[1 + 32 + 3 + 64], 32, "Node %d", i);
          reply(r);
        }
        reply({4, 0, 0, 0, 0});
        break;
      case 5:
        reply({9, 0x00, 0x10, 0xFA, 0x6A});
        break;
      case 10:
        reply({10});
        break;
      case 20:
        reply({12, 0x10, 0x0F, 0, 0, 0, 0, 0, 0, 0, 0});
        break;
      case 31: {  // get channel
        int i = f[1];
        std::vector<uint8_t> r = {18, (uint8_t)i};
        std::string n = i < SLOTS ? name[i] : "";
        for (int k = 0; k < 32; k++) r.push_back(k < (int)n.size() ? n[k] : 0);
        for (int k = 0; k < 16; k++) r.push_back(i < SLOTS ? key[i][k] : 0);
        reply(r);
        break;
      }
      case 63:  // set the default scope, as MyMesh.cpp does: {63, name[31], key[16]}, or shorter for none
        if (oldFirmware) {
          reply({1, 1});
          break;
        }
        scopeSets++;
        if (f.size() >= 1 + 31 + 16) {
          size_t n = strnlen((const char *)&f[1], 31);
          if (n == 0 || n >= 31) {
            reply({1, 6});
            break;
          }
          scopeName = std::string((const char *)&f[1], n);
          memcpy(scopeKey, &f[32], 16);
        } else {
          scopeName.clear();
          memset(scopeKey, 0, 16);
        }
        reply({0});
        break;
      case 64: {  // get the default scope
        if (oldFirmware) {
          reply({1, 1});
          break;
        }
        std::vector<uint8_t> r = {28};
        if (!scopeName.empty()) {
          for (int k = 0; k < 31; k++) r.push_back(k < (int)scopeName.size() ? scopeName[k] : 0);
          r.insert(r.end(), scopeKey, scopeKey + 16);
        }
        reply(r);
        break;
      }
      case 61:  // set path hash mode
        if (oldFirmware || f.size() < 3 || f[1] != 0 || f[2] >= 3) reply({1, 6});
        else hashMode = f[2], reply({0});
        break;
      case 32: {  // set channel
        int i = f[1];
        name[i] = std::string((const char *)&f[2], strnlen((const char *)&f[2], 32));
        memcpy(key[i], &f[34], 16);
        if (dropNextOk) dropNextOk = false;
        else reply({0});
        break;
      }
      default:
        reply({0});
    }
  }
  void run() {
    for (int guard = 0; !toRadio.empty() && guard < 2000; guard++) {
      auto f = toRadio.front();
      toRadio.pop_front();
      handle(f);
    }
  }
  int copiesOf(const uint8_t k[16]) {
    int n = 0;
    for (int i = 0; i < SLOTS; i++) n += !name[i].empty() && !memcmp(key[i], k, 16);
    return n;
  }
};

int main() {
  Companion c;
  FakeRadio r;
  r.c = &c;
  std::vector<std::string> toasts;
  c.nowMs = [] { return T; };
  c.clockValid = [] { return true; };
  c.write = [&](const std::vector<uint8_t> &f) { r.toRadio.push_back(f); };
  c.onResult = [&](bool, const std::string &t) { toasts.push_back(t); };
  // the radio already has Public and "#NWBurbs" (saved by the phone app with capitals)
  r.name[0] = "Public";
  const uint8_t pub[16] = {0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a, 0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72};
  memcpy(r.key[0], pub, 16);
  uint8_t nw[16];
  hashtagKey("#nwburbs", nw);
  r.name[1] = "#NWBurbs";
  memcpy(r.key[1], nw, 16);

  c.connected();
  r.run();
  check(c.channelsReady() && c.channels.size() == 2, "the channel list is read from the radio");

  toasts.clear();
  check(!c.addHashtagChannel("#nwburbs") && r.copiesOf(nw) == 1, "joining #nwburbs when the radio has #NWBurbs adds no second copy");
  check(!toasts.empty() && toasts.back().find("already") != std::string::npos, "...and says it's already there");

  // a lost OK: the radio saves #test, the panel never hears back
  uint8_t tk[16];
  hashtagKey("#test", tk);
  r.dropNextOk = true;
  check(c.addHashtagChannel("#test"), "joining #test is sent");
  r.run();
  check(c.channelBusy(), "while the reply is outstanding the change counts as pending");
  check(!c.addHashtagChannel("#test") && r.copiesOf(tk) == 1, "a second tap while it's pending adds nothing");
  T += 9000;
  c.tick();  // the radio didn't answer: time out
  r.run();
  check(c.channelByKey(tk) != nullptr, "after a lost OK the read-back shows #test is on the radio");
  check(!c.addHashtagChannel("#test") && r.copiesOf(tk) == 1, "so trying again doesn't make a second #test");

  // a slot that empties behind the panel's back (the phone app removed it): no chat left over
  check(c.conv("c:1") != nullptr, "(the #NWBurbs chat exists before)");
  r.name[1] = "";
  memset(r.key[1], 0, 16);
  c.connected();
  r.run();
  check(c.conv("c:1") == nullptr, "a slot that reads back empty leaves no chat behind");

  // a duplicate made elsewhere (two slots, one key): marked, pointed out once, repeats counted in either chat
  r.name[1] = "#nwburbs";
  memcpy(r.key[1], nw, 16);
  r.name[5] = "#nwburbs";
  memcpy(r.key[5], nw, 16);
  toasts.clear();
  c.connected();
  r.run();
  RChannel *d5 = c.channelByIdx(5);
  check(d5 && d5->dupOf == 1, "a channel in two slots is marked as a duplicate");
  int said = 0;
  for (auto &t : toasts) said += t.find("twice") != std::string::npos;
  check(said == 1, "...and pointed out once");

  // path hash size
  r.hashMode = 1;
  c.connected();
  r.run();
  check(c.pathHashMode == 1, "the radio's path hash size is read (2 bytes)");
  c.setPathHashSize(3);
  r.run();
  check(r.hashMode == 2 && c.pathHashMode == 2, "setting 3 bytes reaches the radio");
  c.setPathHashSize(4);
  r.run();
  check(r.hashMode == 2, "a size the radio doesn't have is not sent");
  r.oldFirmware = true;
  c.connected();
  r.run();
  check(c.pathHashMode == -1, "older radio firmware: the setting is hidden");
  c.setPathHashSize(2);
  r.run();
  check(r.hashMode == 2, "...and nothing is sent to it");

  // region scope (the radio's default scope, firmware 1.15+)
  check(c.scopeState == -1, "older radio firmware: the region scope setting is hidden");
  c.setScope("sco");
  r.run();
  check(r.scopeSets == 0, "...and nothing is sent to it");
  r.oldFirmware = false;
  c.connected();
  r.run();
  check(c.scopeState == 0 && c.scope.empty(), "a radio with no region scope set says so");
  c.setScope("#sco ");
  r.run();
  // SHA-256("#sco"), first 16 bytes: the key MeshCore's TransportKeyStore::getAutoKeyFor() makes of the name
  static const uint8_t scoKey[16] = {0xa1, 0x86, 0x7c, 0xe3, 0x05, 0xc1, 0x44, 0x2c, 0x18, 0x52, 0x26, 0xdd, 0x79, 0xca, 0x32, 0x9f};
  check(r.scopeName == "sco" && !memcmp(r.scopeKey, scoKey, 16), "setting a region sends its name without the # and the key made of \"#name\"");
  check(c.scopeState == 1 && c.scope == "sco", "...and the panel shows it");
  c.connected();
  r.run();
  check(c.scopeState == 1 && c.scope == "sco", "the region the radio holds is read on connecting");
  int sets = r.scopeSets;
  c.setScope("two words");
  c.setScope("$private");
  r.run();
  check(r.scopeSets == sets && r.scopeName == "sco", "a name that can't be a public region is not sent");
  c.setScope("");
  r.run();
  check(r.scopeName.empty() && c.scopeState == 0 && c.scope.empty(), "clearing it reaches the radio");

  // a full contact list that takes 28 s to arrive (350 contacts, as OE9MHV's radio: issue #26)
  r.contactCount = 350;
  r.msPerContact = 80;
  c.connected();
  r.run();
  check(c.contacts.size() == 350, "a contact list that takes 28 s to arrive is read whole");
  check(c.state == R_READY && c.channelsReady(), "...and the radio becomes ready, with its channels read");
  r.contactCount = 0;
  r.msPerContact = 0;

  printf(fails ? "RADIO TESTS FAILED (%d)\n" : "RADIO TESTS OK\n", fails);
  return fails ? 1 : 0;
}
