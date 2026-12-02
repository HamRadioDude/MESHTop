#include "core/model.h"
#include "core/textfix.h"
#include <cstdio>
#include <cassert>
using namespace st;
static int64_t T = 1794800000000LL;
int main() {
  Model m; m.nowMs = [] { return T; };
  int routes = 0; std::vector<Alert> alerts; Route last;
  m.onRoute = [&](const Route &r) { routes++; last = r; };
  m.onAlert = [&](const Alert &a) { alerts.push_back(a); };
  m.cfg.radiusMi = 40; m.cfg.keywords = "anyone"; m.cfg.mentionNames = "Bravo-RPT"; m.cfg.alertNewNodes = true;
  auto K = [](char c, char d) { return std::string(1, c) + std::string(1, d) + std::string(62, d); };
  m.upsertNode(K('a','1'), "Alpha-RPT", "repeater", true, 41.90, -87.70, 0);
  m.upsertNode(K('b','2'), "Bravo-RPT", "repeater", true, 41.80, -87.90, 0);
  m.upsertNode(K('c','3'), "Charlie", "companion", true, 41.70, -87.60, T - 3*3600000LL);
  m.upsertNode(K('d','4'), "FarAway", "repeater", true, 34.05, -118.24, 0);
  Observer o; o.id = K('f','6'); o.name = "Obs-Home"; o.hasLoc = true; o.lat = 41.88; o.lon = -87.63; m.setObservers({o});
  m.cfg.myNodesText = "Charlie"; m.markDirectoryReady();
  MyNodeCard c; c.key = K('c','3'); c.name = "Charlie"; c.last = T - 3*3600000LL; m.setMyCards({c});
  T += 1000;
  // 1 advert via resolved path
  PacketIn p; p.hash="h1"; p.typeName="ADVERT"; p.pubKey=K('a','1'); p.name="Alpha-RPT"; p.hasLoc=true; p.lat=41.9; p.lon=-87.7;
  p.hops={"b2"}; p.resolved={K('b','2')}; p.observerId=K('f','6'); p.observerName="Obs-Home"; m.handlePacket(p);
  printf("advert route pts=%zu (expect 3)\n", last.pts.size());
  // 2 channel msg via prefixes, keyword + mention
  PacketIn q; q.hash="h2"; q.typeName="GRP_TXT"; q.channel="#chicago"; q.sender="KB9"; q.text="anyone hear @[Bravo-RPT]?"; q.hops={"a1","b2"}; q.observerId=K('f','6'); m.handlePacket(q);
  printf("channel route who=%s txt=%s pts=%zu\n", last.who.c_str(), last.txt.c_str(), last.pts.size());
  // 3 far away advert dropped (LA hop to Chicago observer > 250mi)
  int before = routes; PacketIn f; f.hash="h3"; f.typeName="ADVERT"; f.pubKey=K('d','4'); f.observerId=K('f','6'); m.handlePacket(f);
  printf("far advert routes added=%d (expect 0)\n", routes - before);
  // 4 control filtered by default
  before = routes; PacketIn a; a.hash="h4"; a.typeName="ACK"; a.hops={"a1"}; a.observerId=K('f','6'); m.handlePacket(a);
  printf("ack routes added=%d (expect 0)\n", routes - before);
  // 5 duplicate same path dropped
  before = routes; m.handlePacket(q); printf("dup routes added=%d (expect 0)\n", routes - before);
  // 6 trace with Charlie (my node, quiet 3h) -> back alert
  PacketIn t; t.hash="h5"; t.typeName="TRACE"; t.hops={"c3","a1"}; t.observerId=K('f','6'); m.handlePacket(t);
  // 7 new node advert
  PacketIn n; n.hash="h6"; n.typeName="ADVERT"; n.pubKey=K('a','7'); n.name="Brand-New"; n.hasLoc=true; n.lat=41.85; n.lon=-87.65; n.observerId=K('f','6'); m.handlePacket(n);
  for (auto &al : alerts) printf("ALERT [%d] %s | %s\n", al.kind, al.title.c_str(), al.body.c_str());
  printf("mentionMatch: %d %d %d %d\n", mentionMatch("@[Ridge-RPT] up?","Ridge-RPT"), mentionMatch("hi @ridge-rpt!","Ridge-RPT"), mentionMatch("@Ridge-RPT2","Ridge-RPT"), mentionMatch("Ridge-RPT","Ridge-RPT"));
  printf("channels=%zu first=%s unread=%d msgs=%zu feed=%zu\n", m.channels.size(), m.channels[0].name.c_str(), m.channels[0].unread, m.messages["chicago"].size(), m.feed.size());
  // silent check: NoGps-like node never heard -> uses lastHeard from card
  T += 7*3600000LL; m.checkSilent(); printf("after 7h silent alerts total=%zu last=%s\n", alerts.size(), alerts.back().title.c_str());
  // CHATTER memory budget: 50 channels x 60 messages -> each channel <= 40, total <= 800, newest channel kept whole
  for (int c = 0; c < 50; c++)
    for (int i = 0; i < 60; i++) {
      T += 1000;
      PacketIn g; g.hash = "c" + std::to_string(c) + "m" + std::to_string(i); g.typeName = "GRP_TXT";
      g.channel = "#ch" + std::to_string(c); g.sender = "S" + std::to_string(i); g.text = "msg " + std::to_string(i);
      g.observerId = K('f','6'); m.handlePacket(g);
    }
  size_t maxPer = 0;
  for (auto &kv : m.messages) maxPer = std::max(maxPer, kv.second.size());
  printf("chat budget: total=%zu (<=800) max per channel=%zu (<=40) newest channel=%zu (expect 40)\n", m.chatCount(), maxPer, m.messages["#ch49"].size());
  if (m.chatCount() > 800 || maxPer > 40 || m.messages["#ch49"].size() != 40) { printf("FAIL chat budget\n"); return 1; }
  {  // names on screen: tidied, never blank; the stored name is not touched. With "emoji in names" off the
     // emoji are left out; with it on (the default) they stay and only the marks that draw nothing go.
    struct Case { const char *in, *id, *want; };
    Case plain[] = {
        {"\xE2\x9A\xBE\xEF\xB8\x8FTown Ctr Prk\xF0\x9F\x8D\x93", "", "Town Ctr Prk"},  // baseball + variation selector, strawberry
        {"Base\xF0\x9F\x94\xB5", "", "Base"},
        {"Joe \xF0\x9F\x93\xA1 Repeater", "", "Joe Repeater"},  // no doubled space where the emoji was
        {"\xF0\x9F\x8D\x93\xF0\x9F\x8D\x93", "a1b2c3d4e5f60718", "a1b2c3d4"},  // all emoji: the start of the ID
        {"\xF0\x9F\x8D\x93", "", "(unnamed)"},
        {"#nwburbs", "", "#nwburbs"},
        {"Caf\xC3\xA9 Node", "", "Cafe Node"},
        {"", "abcd", ""},
    };
    Case withEmoji[] = {
        {"\xE2\x9A\xBE\xEF\xB8\x8FTown Ctr Prk\xF0\x9F\x8D\x93", "", "\xE2\x9A\xBETown Ctr Prk\xF0\x9F\x8D\x93"},  // the selector goes, the emoji stay
        {"Joe \xF0\x9F\x93\xA1 Repeater", "", "Joe \xF0\x9F\x93\xA1 Repeater"},
        {"\xF0\x9F\x8D\x93\xF0\x9F\x8D\x93", "a1b2c3d4e5f60718", "\xF0\x9F\x8D\x93\xF0\x9F\x8D\x93"},
        {"\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD Base", "", "\xF0\x9F\x91\x8D Base"},  // skin tone dropped
        {"\xE4\xB8\xAD\xE6\x96\x87", "abcd1234ef", "abcd1234"},  // no pictures for these: the start of the ID
        {"Caf\xC3\xA9 \xE2\x98\x95", "", "Cafe \xE2\x98\x95"},
        {"\xEF\xB8\x8F", "", "(unnamed)"},  // nothing but a mark that draws nothing
        {"#nwburbs", "", "#nwburbs"},
    };
    int bad = 0, n = 0;
    for (int pass = 0; pass < 2; pass++) {
      emojiInNames() = pass == 1;
      for (auto &c : pass ? withEmoji : plain) {
        if (!c.in) continue;
        n++;
        std::string got = displayName(c.in, c.id);
        if (got != c.want) {
          printf("FAIL displayName(\"%s\") with emoji %s = \"%s\", wanted \"%s\"\n", c.in, pass ? "on" : "off", got.c_str(), c.want);
          bad++;
        }
      }
    }
    printf("names on screen: %d of %d cases right\n", n - bad, n);
    if (bad) return 1;
    // message text: emoji stay whatever the names setting is; characters without a picture still go
    struct { const char *in, *want; } texts[] = {
        {"@[\xF0\x9F\xA6\x8A" "FoxNet] hi \xE2\x9D\xA4\xEF\xB8\x8F", "@\xF0\x9F\xA6\x8A" "FoxNet hi \xE2\x9D\xA4"},
        {"\xE2\x9E\xA1 go", "\xE2\x9E\xA1 go"},  // an arrow that has a picture
        {"a \xE2\x86\x92 b", "a -> b"},           // one that hasn't: still written out
        {"\xE4\xB8\xAD ok", "ok"},
        {"1\xEF\xB8\x8F\xE2\x83\xA3 first", "1 first"},  // a keycap: the digit stays
    };
    emojiInNames() = false;
    for (auto &t : texts)
      if (displayText(t.in) != t.want) {
        printf("FAIL displayText(\"%s\") = \"%s\", wanted \"%s\"\n", t.in, displayText(t.in).c_str(), t.want);
        bad++;
      }
    emojiInNames() = true;
    // UTF-8 helpers used when a message is typed and sent
    std::string s = "a\xF0\x9F\x91\x8D" "b";
    bool u = utf8(0x1F44D) == "\xF0\x9F\x91\x8D" && utf8('A') == "A" && utf8(0xE9) == "\xC3\xA9" && utf8(0x2764) == "\xE2\x9D\xA4" &&
             utf8Offset(s, 0) == 0 && utf8Offset(s, 1) == 1 && utf8Offset(s, 2) == 5 && utf8Offset(s, 9) == 6 &&
             utf8Before(s, 5) == 0x1F44D && utf8Before(s, 1) == 'a' && utf8Before(s, 0) == 0 && utf8Before(s, 6) == 'b' &&
             utf8Clip(s, 6) == s && utf8Clip(s, 5) == "a\xF0\x9F\x91\x8D" && utf8Clip(s, 4) == "a" && utf8Clip(s, 1) == "a" && utf8Clip(s, 0).empty() &&
             isEmoji(0x1F44D) && isEmoji(0xA9) && !isEmoji('A') && !isEmoji(0xFE0F) && isEmojiModifier(0xFE0F) && isEmojiModifier(0x1F3FD) && !isEmojiModifier(0x1F44D);
    if (!u) printf("FAIL UTF-8 helpers\n"), bad++;
    printf("message text and UTF-8 helpers: %s\n", bad ? "FAILED" : "ok");
    if (bad) return 1;
  }
}
