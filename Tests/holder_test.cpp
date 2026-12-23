//
//  holder_test.cpp
//  Runs the real IntelBTIdle.cpp against Tests/mock. One scenario per process, because the routes can't be undone:
//    g++ -std=c++17 -g -fsanitize=address,undefined -DMODULE_VERSION=test -DPRODUCT_NAME=IntelBTIdle \
//        -ITests/mock -IIntelBTIdle Tests/holder_test.cpp -o holder_test -pthread
//    for t in $(./holder_test); do ASAN_OPTIONS=detect_leaks=0 ./holder_test $t || echo "FAILED: $t"; done
//

#include "mock/mock.hpp"
#define private public
#include "../IntelBTIdle/IntelBTIdle.cpp"
#undef private

#define CHECK(x) do { if (!(x)) { printf("  line %d: %s\n", __LINE__, #x); fflush(stdout); _Exit(1); } } while (0)

static void seconds(double n) { std::this_thread::sleep_for(std::chrono::microseconds(uint64_t(n * kSecondUs))); }
static bool eventually(double limit, const std::function<bool()> &f)
{
    for (uint64_t end = mockNow() + uint64_t(limit * kSecondUs); mockNow() < end; seconds(0.1))
        if (f()) return true;
    return f();
}
static OSObject *published(const char *key)
{
    auto dict = OSDynamicCast(OSDictionary, IOService::getResourceService()->getProperty("IntelBTIdle"));
    auto i = dict ? dict->m.find(key) : decltype(dict->m.find(key)) {};
    return dict && i != dict->m.end() ? i->second : nullptr;
}

static IntelBTIdlePlugin plugin;

// For the watchdog in main(): steps a long test has finished, and a request to pause its background load.
static std::atomic<int> progress {0};
static std::atomic<bool> pauseLoad {false};
static void waitWhilePaused() { while (pauseLoad) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }

struct Setup {
    IOUSBHostDevice device;
    IOUSBHostInterface iface;
    IOService client;
    IntelBTIdleBTInterface *holder {nullptr};
    explicit Setup(bool load = true, bool firmware = true) {
        iface.provider = &device;
        iface.children.push_back(&client);
        if (firmware) device.setProperty("FirmwareLoaded", kOSBooleanTrue);
        plugin.init();
        if (load) lilu.load();
    }
    bool match() {
        holder = new IntelBTIdleBTInterface;
        SInt32 score = 0;
        if (!holder->probe(&iface, &score) || !holder->start(&iface)) { holder->release(); holder = nullptr; }
        return holder != nullptr;
    }
    bool held() { return holder && iface.isOpen(holder); }
    void terminate() {
        holder->willTerminate(&iface, 0); holder->stop(&iface); holder->release(); holder = nullptr;
        gone();
    }
    // The holder is freed, by a check that was still running if need be: its reference on the interface is gone.
    void gone() { CHECK(eventually(20, [&] { return iface.refs == 1; })); }
};

// Bluetooth off: taken and given a policy; on: handed over at once; off again: taken back soon.
static void basic()
{
    Setup s;
    CHECK(s.match());
    CHECK(eventually(20, [&] { return s.held(); }));
    CHECK(eventually(5, [&] { return s.iface.policy == 2000u; }));
    CHECK(s.iface.open(&s.client) && s.iface.isOpen(&s.client));
    seconds(15);
    CHECK(s.iface.isOpen(&s.client));
    s.iface.close(&s.client);
    CHECK(eventually(20, [&] { return s.held(); }));
    s.terminate();
    CHECK(!s.iface.isOpen());
}

// IOUSBHostInterface::open can't be routed: the holder must not lock bluetoothd out.
static void open_route_missing()
{
    mockMissingSymbols.insert("__ZN18IOUSBHostInterface4openEP9IOServicejPv");
    Setup s;
    s.match();
    seconds(20);
    CHECK(!s.iface.isOpen());
    CHECK(s.iface.open(&s.client));
    CHECK(published("OpenHookRouted") == kOSBooleanFalse);
    if (s.holder) { s.iface.close(&s.client); s.terminate(); }
}

// The interface is matched before Lilu has patched IOUSBHostFamily.
static void matched_before_route()
{
    Setup s(false);
    CHECK(s.match());
    seconds(10);
    CHECK(!s.iface.isOpen());
    lilu.load();
    CHECK(eventually(20, [&] { return s.held(); }));
    s.terminate();
}

// A client that calls open with the work loop's gate held, at the moment the holder opens the interface.
static void open_inside_gate()
{
    Setup s;
    CHECK(s.match());
    for (int i = 0; i < 40; i++) {
        CHECK(eventually(20, [&] { return s.held(); }));
        s.iface.workLoop.gate.lock();
        // The holder's next check runs into the gate meanwhile
        s.holder->schedule(0);
        seconds(1);
        bool ok = s.iface.open(&s.client);
        s.iface.workLoop.gate.unlock();
        CHECK(ok);
        s.iface.close(&s.client);
    }
    s.terminate();
}

// The client's open fails after the handover: the holder must not leave the interface free for a minute.
static void client_open_fails()
{
    Setup s;
    CHECK(s.match());
    CHECK(eventually(20, [&] { return s.held(); }));
    seconds(2);
    s.iface.refuse = 100;
    CHECK(!s.iface.open(&s.client));
    s.iface.refuse = 0;
    CHECK(eventually(20, [&] { return s.held(); }));
    s.terminate();
}

// The client closes the interface while a check that has just seen it open is about to end.
static void close_during_check()
{
    Setup s;
    CHECK(s.iface.open(&s.client));
    std::atomic<bool> done {false};
    std::thread closer;
    // The close starts on another thread and has to wait for the gate until the check is over
    s.client.onGetName = [&] { if (!done) { closer = std::thread([&] { s.iface.close(&s.client); }); seconds(1); done = true; } };
    CHECK(s.match());
    CHECK(eventually(10, [&] { return done.load(); }));
    closer.join();
    CHECK(eventually(20, [&] { return s.held(); }));
    s.terminate();
}

// The device goes away while a check runs and another one is already armed.
static void terminate_during_check()
{
    for (int i = 0; i < 30; i++) {
        static Setup *s = new Setup;
        CHECK(s->match());
        CHECK(eventually(20, [&] { return s->held(); }));
        CHECK(s->iface.open(&s->client));
        std::atomic<bool> inside {false}, left {false};
        s->client.onGetName = [&] { inside = true; seconds(3); left = true; };
        s->holder->schedule(0);
        CHECK(eventually(20, [&] { return inside.load(); }));
        s->holder->schedule(0);
        s->holder->willTerminate(&s->iface, 0);
        CHECK(left);  // no check may still be running once the holder has given up the interface
        s->terminate();
        s->client.onGetName = nullptr;
        s->iface.close(&s->client);
        CHECK(!s->iface.isOpen());
    }
}

// macOS calls willTerminate and stop with the gate held, while a check waits for that same gate (deadlock before 1.9.4).
static void terminate_inside_gate()
{
    for (int i = 0; i < 40; i++) {
        static Setup *s = new Setup;
        CHECK(s->match());
        if (i % 2) CHECK(eventually(20, [&] { return s->held(); }));
        s->iface.workLoop.gate.lock();
        s->holder->schedule(0);
        seconds(1);
        s->holder->willTerminate(&s->iface, 0);
        CHECK(!s->iface.isOpen());
        s->holder->stop(&s->iface);
        s->holder->release();
        s->holder = nullptr;
        s->iface.workLoop.gate.unlock();
        s->gone();
        CHECK(!s->iface.isOpen());
    }
}

static void seize()
{
    Setup s;
    CHECK(s.match());
    CHECK(eventually(20, [&] { return s.held(); }));
    // Straight to the original, so only the close request message can free the interface
    CHECK(IOUSBHostInterface::originalOpen(static_cast<IOService *>(&s.iface), &s.client, kIOServiceSeize, nullptr));
    CHECK(s.iface.isOpen(&s.client));
    s.iface.close(&s.client);
    s.terminate();
}

// bluetoothd switches quickly, with the holder's checks running all the time: its open must never fail.
static void stress()
{
    Setup s;
    s.iface.openDelayUs = 30;
    CHECK(s.match());
    CHECK(eventually(20, [&] { return s.held(); }));
    std::atomic<bool> stop {false};
    std::thread checks([&] {
        while (!stop) { waitWhilePaused(); __atomic_store_n(&s.holder->freePolls, 5U, __ATOMIC_SEQ_CST); s.holder->schedule(0); std::this_thread::sleep_for(std::chrono::microseconds(50)); }
    });
    std::thread poke([&] { while (!stop) { waitWhilePaused(); publishDiag(); std::this_thread::sleep_for(std::chrono::microseconds(50)); } });
    for (int i = 0; i < 3000; i++) {
        bool gated = i % 2;
        if (gated) s.iface.workLoop.gate.lock();
        bool ok = s.iface.open(&s.client, i % 3 ? 0 : kIOServiceSeize);
        if (gated) s.iface.workLoop.gate.unlock();
        CHECK(ok);
        if (i % 7 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
        CHECK(s.iface.isOpen(&s.client));
        s.iface.close(&s.client);
        if (i % 5 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        progress++;
    }
    stop = true;
    checks.join();
    poke.join();
    s.terminate();
    CHECK(!s.iface.isOpen());
}

// Tells a deadlock from a slow machine. The stress test's background threads take the same locks in a tight loop, so
// they can starve the test. If nothing moves for 30 s they are paused: a starved test goes on, a deadlocked one doesn't.
static void watchdog()
{
    auto movedWithin = [](int limit) {
        for (int before = progress, i = 0; i < limit * 10; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (progress != before) return true;
        }
        return false;
    };
    auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::minutes(5)) {
        if (movedWithin(30)) continue;
        int at = progress;
        pauseLoad = true;
        if (!movedWithin(30)) { printf("  deadlock at step %d\n", at); fflush(stdout); _Exit(3); }
        printf("  starved at step %d, went on without the background load\n", at); fflush(stdout);
        pauseLoad = false;
    }
    printf("  too slow: step %d after 5 minutes\n", progress.load()); fflush(stdout); _Exit(4);
}

int main(int argc, char **argv)
{
    static const std::map<std::string, void (*)()> tests {
        {"basic", basic}, {"open_route_missing", open_route_missing}, {"matched_before_route", matched_before_route},
        {"open_inside_gate", open_inside_gate}, {"client_open_fails", client_open_fails},
        {"close_during_check", close_during_check}, {"terminate_during_check", terminate_during_check},
        {"terminate_inside_gate", terminate_inside_gate},
        {"seize", seize}, {"stress", stress}
    };
    if (argc < 2) {
        for (auto &t : tests) puts(t.first.c_str());
        return 0;
    }
    auto t = tests.find(argv[1]);
    if (t == tests.end())
        return 2;
    std::thread(watchdog).detach();
    t->second();
    printf("%s: passed\n", argv[1]);
    fflush(stdout);
    _Exit(0);
}
