#include "switcher_addon_api.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace {
std::mutex guard;
VtrPonInputWake wake = nullptr;
void *context = nullptr;
std::atomic_int source{1};
std::atomic_int polls{0};
std::atomic_int opens{0}, writes{0};
int notifications = 0;
std::string requestedIp, reportedIp;
void *create() { return &source; }
void destroy(void *) {}
int openDevice(void *, const char *ip, char *, uint32_t) {
  std::lock_guard lock(guard);
  requestedIp = ip;
  ++opens;
  return 1;
}
void closeDevice(void *) {
  std::lock_guard lock(guard);
  wake = nullptr;
  context = nullptr;
}
int name(void *, char *value, uint32_t capacity, char *, uint32_t) {
  constexpr char model[] = "ATEM fixture";
  if (capacity < sizeof(model)) return 0;
  std::memcpy(value, model, sizeof(model));
  return 1;
}
int getInput(void *, int64_t *value, char *, uint32_t) {
  ++polls;
  *value = source.load();
  return *value >= 0;
}
int setInput(void *, int64_t value, char *, uint32_t) {
  ++writes;
  source.store(int(value));
  return 1;
}
int fade(void *, int, char *, uint32_t) { ++writes; return 1; }
const VtrPonSwitcherAddonApiV1 api{1, sizeof(VtrPonSwitcherAddonApiV1), "vtr-pon-atem-addon",
    "Fixture", create, destroy, openDevice, closeDevice, name, getInput, setInput, fade, nullptr};
}

extern "C" VTRPON_SWITCHER_ADDON_EXPORT const VtrPonSwitcherAddonApiV1 *
vtrpon_switcher_addon_get_api(uint32_t version) { return version == 1 ? &api : nullptr; }

#ifndef LEGACY_ATEM_FIXTURE
extern "C" VTRPON_SWITCHER_ADDON_EXPORT int
vtrpon_switcher_get_ip_v1(void *, char *ip, uint32_t capacity) {
  std::lock_guard lock(guard);
  if (reportedIp.empty() || reportedIp.size() >= capacity) return 0;
  std::memcpy(ip, reportedIp.c_str(), reportedIp.size() + 1);
  return 1;
}

extern "C" VTRPON_SWITCHER_ADDON_EXPORT int
vtrpon_switcher_watch_input_v1(void *, VtrPonInputWake fn, void *client) {
  std::lock_guard lock(guard);
  wake = fn;
  context = client;
  return 1;
}
#endif

extern "C" VTRPON_SWITCHER_ADDON_EXPORT int
fixtureConnection(const char *report, const char *expected, int openCount, int writeCount) {
  std::lock_guard lock(guard);
  reportedIp = report;
  if (requestedIp == expected && opens.load() == openCount && writes.load() == writeCount) return 1;
  std::fprintf(stderr, "Expected IP '%s', %d opens, %d writes. Got '%s', %d opens, %d writes.\n",
               expected, openCount, writeCount, requestedIp.c_str(), opens.load(), writes.load());
  return 0;
}

extern "C" VTRPON_SWITCHER_ADDON_EXPORT int fixtureEvent(int input, int notify) {
  std::lock_guard lock(guard);
  source.store(input);
  if (notify && wake) {
    ++notifications;
    wake(context);
  }
  return polls.load();
}

extern "C" VTRPON_SWITCHER_ADDON_EXPORT int fixtureNotifications() {
  std::lock_guard lock(guard);
  return notifications;
}
