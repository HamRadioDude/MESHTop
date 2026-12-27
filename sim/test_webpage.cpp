// Issue #33: a bot-check web page must be recognised before the reply is read as JSON.
// Shows why: ArduinoJson reads an HTML page through a filter as fine (iTracMan's finding), and checks that
// webpage::looksLike() catches pages without ever mistaking real CoreScope data for one.
// Build: g++ -std=c++20 -I../src -I<ArduinoJson>/src test_webpage.cpp -o test_webpage
#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "core/webpage.h"

static int fails = 0;
static void check(bool ok, const char *what) {
  printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) fails++;
}

int main() {
  const std::string anubis =
      "<!doctype html><html lang=\"en\"><head><title>Making sure you&#39;re not a bot!</title>"
      "<script id=\"anubis_challenge\" type=\"application/json\">{\"rules\":{\"difficulty\":4}}</script></head>"
      "<body><h1>Making sure you're not a bot!</h1></body></html>";

  // the cause: with the observers filter the page reads as Ok, without it as InvalidInput
  JsonDocument f, doc;
  JsonObject o = f["observers"][0].to<JsonObject>();
  o["id"] = true;
  DeserializationError withFilter = deserializeJson(doc, anubis.data(), anubis.size(), DeserializationOption::Filter(f));
  JsonDocument doc2;
  DeserializationError without = deserializeJson(doc2, anubis.data(), anubis.size());
  printf("       ArduinoJson on the page: with filter %s, without %s\n", withFilter.c_str(), without.c_str());
  check(!withFilter, "a filtered read calls the page fine (why the old check never ran)");
  check((bool)without, "an unfiltered read fails on the page");

  // the fix
  check(webpage::looksLike(anubis.data(), anubis.size()), "Anubis page is seen as a web page");
  const std::string spaced = "\r\n  \t<html><body>Just a moment...</body></html>";
  check(webpage::looksLike(spaced.data(), spaced.size()), "page after blank lines is seen");
  const std::string bom = "\xEF\xBB\xBF<!DOCTYPE html><html></html>";
  check(webpage::looksLike(bom.data(), bom.size()), "page after a UTF-8 BOM is seen");

  const char *data[] = {
      "{\"observers\":[{\"id\":\"abc\",\"name\":\"<b>odd name</b>\"}]}",
      "  [ {\"public_key\":\"00ff\"} ]",
      "\xEF\xBB\xBF{\"nodes\":[]}",
      "{\"error\":\"<html> in a string\"}",
  };
  bool none = true;
  for (const char *d : data) none = none && !webpage::looksLike(d, strlen(d));
  check(none, "CoreScope data is never taken for a web page, even with '<' inside it");
  check(!webpage::looksLike("", 0), "an empty reply is not a web page");
  check(!webpage::looksLike("      ", 6), "a blank reply is not a web page");

  printf("webpage test: %s (%d failed)\n", fails ? "FAILED" : "OK", fails);
  return fails ? 1 : 0;
}
