// Runs the firmware driver of src/driver (USBDeviceController, BtIntel, IntelBluetoothOpsGen1/2/3, unmodified) on the
// host against a simulated Intel controller at the USB level, with real firmware files of fw/. ASan/LSan check the
// buffers and the references.
//
//   make -C tests            VERBOSE=1 ./build/driver_sim prints the driver's log

#include "IntelBluetoothOpsGen1.hpp"
#include "IntelBluetoothOpsGen2.hpp"
#include "IntelBluetoothOpsGen3.hpp"
#include "FwData.h"
#include "BtAcpi.h"
#include "HostDefaults.h"
#include <deque>

bool g_verbose = getenv("VERBOSE") != nullptr;
uint64_t g_now = 1;
int gIOServicePlane;
int g_lateCompletions;
IOUSBHostPipe *g_pendingPipe;
ChipPort *g_chip;
std::string g_bootArgs;

// The ACPI packages of the port of the controller, as nested lists: {"BRDS", {0, {0x12, 1, ...}}}
struct Acpi {
    bool list = false;
    uint32_t value = 0;
    std::vector<Acpi> items;
    Acpi(int v) : value((uint32_t)v) {}
    Acpi(std::initializer_list<Acpi> l) : list(true), items(l) {}
    OSObject *object() const {
        if (!list) return OSNumber::withNumber(value, 32);
        auto a = OSArray::withCapacity(1);
        for (auto &i : items) { auto o = i.object(); a->setObject(o); o->release(); }
        return a;
    }
};
static std::vector<std::pair<std::string, Acpi>> g_acpi;
OSArray *ibtCopyAcpiPackage(IOUSBHostDevice *, const char *method) {
    for (auto &m : g_acpi)
        if (m.first == method) return OSDynamicCast(OSArray, m.second.object());
    return nullptr;
}

typedef std::vector<uint8_t> Bytes;
static int g_fail = 0, g_checks = 0;
static const char *g_case = "";
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL [%s] line %d: %s\n", g_case, __LINE__, #c); } } while (0)

static Bytes file(const char *name) {
    const FwDesc *d = findFwByName(name);
    if (!d) { fprintf(stderr, "no %s\n", name); exit(2); }
    Bytes out(d->rawSize);
    uint n = (uint)out.size();
    if (!uncompressFirmware(out.data(), &n, (unsigned char *)d->data, (uint)d->size)) exit(2);
    return out;
}
static Bytes slice(const Bytes &b, size_t from, size_t to) { return Bytes(b.begin() + from, b.begin() + to); }

struct FakeChip : ChipPort {
    // configuration
    bool tlv = false, gen1 = false, operational = false;
    Bytes version;              // parameters of the Read Version answer, without the status
    Bytes operationalVersion;   // the same once the firmware runs
    uint16_t devRevid = 0;
    Bytes image;                // the .sfi expected
    size_t payload = 644;
    Bytes script;               // the .bseq expected (Gen1)
    int strays = 0;             // unrelated events before every answer
    int refuseFragment = -1;    // the secure send refused
    uint8_t downloadResult = 0;
    uint64_t bootDelay = 0;     // ms from the reset to the bootup notification
    bool hostReads = false;     // answers the reads of readHostDefaults()
    uint8_t leFeatures1 = 0x09; // 2M and Coded PHY
    uint16_t refuseOpcode = 0;
    enum { Normal, Refused, OddSize } newVersion = Normal;  // the answer to the TLV Read Version while running
    int stallInterrupt = -1, stallBulk = -1;    // the read that ends in a stall instead of an event
    bool emptyTransfers = false;                // an empty transfer after every event
    enum { ResultInterrupt, ResultBulkBefore, ResultBulkAfter } resultOn = ResultInterrupt;
    bool bulkStrays = false;                    // an unrelated event before every answer of the bulk endpoint
    int interruptReads = 0, bulkReads = 0;
    bool wrongPatchAnswer = false, flood = false, failTransfer = false, silent = false;

    // what happened
    Bytes got[4];               // secure send data by fragment type
    int fragments = 0, ddc = 0, bootloaderResets = 0;
    uint32_t bootAddr = 0xffffffff;
    std::vector<int> mfgExits;
    std::vector<Bytes> commands;    // every command on the control endpoint
    uint64_t bootAt = 0;
    size_t scriptPos = 0;
    std::deque<Bytes> intr, bulk;

    void event(Bytes e) {
        for (int i = 0; i < strays; i++) intr.push_back(i % 2 ? Bytes{0xff, 2, 0x55, 1} : Bytes{0x0e, 4, 1, 0x34, 0x12, 0});
        intr.push_back(e);
        if (emptyTransfers) intr.push_back({});
    }
    static Bytes complete(uint16_t op, Bytes params) {
        Bytes e {0x0e, (uint8_t)(3 + params.size()), 1, (uint8_t)op, (uint8_t)(op >> 8)};
        e.insert(e.end(), params.begin(), params.end());
        return e;
    }
    void control(const uint8_t *c, size_t n) override {
        uint16_t op = c[0] | c[1] << 8;
        if (n != 3u + c[2]) { fprintf(stderr, "bad command length\n"); abort(); }
        if (silent) return;
        commands.push_back(Bytes(c, c + n));
        if (op == refuseOpcode) { event(complete(op, {0x0c})); return; }
        if (gen1 && scriptPos < script.size() && !memcmp(&script[scriptPos + 1], c, n)) {
            // the command of the file at this position: answer with its events
            scriptPos += 1 + n;
            while (scriptPos < script.size() && script[scriptPos] == 2) {
                size_t len = 2 + script[scriptPos + 2];
                Bytes e = slice(script, scriptPos + 1, scriptPos + 1 + len);
                if (wrongPatchAnswer && scriptPos > script.size() / 2) e.back() ^= 1;
                event(e);
                scriptPos += 1 + len;
            }
            return;
        }
        switch (op) {
            case 0xfc05: {
                if (operational && c[2] == 1 && newVersion != Normal) {
                    event(complete(op, newVersion == Refused ? Bytes{0x12} : Bytes{0, 0x37, 0x13, 0, 0x23, 0, 0, 0, 0, 0, 0, 0, 0}));
                    break;
                }
                Bytes p {0};
                const Bytes &v = operational && !operationalVersion.empty() ? operationalVersion : version;
                p.insert(p.end(), v.begin(), v.end());
                event(complete(op, p));
                break;
            }
            case 0xfc0d: {
                Bytes p(sizeof(IntelBootParams), 0);
                p[4] = (uint8_t)devRevid; p[5] = (uint8_t)(devRevid >> 8);
                event(complete(op, p));
                break;
            }
            case 0xfc01:
                if (c[3] == 1) { bootloaderResets++; break; }
                memcpy(&bootAddr, c + 7, 4);
                operational = true;
                bootAt = g_now + bootDelay * 1000000ull;
                event({0xff, 7, 0x02, 0, 0, 0, 0, 0, 0});
                break;
            case 0xfc11:
                if (c[3] == 0) mfgExits.push_back(c[4]);
                event(complete(op, {0}));
                break;
            case 0xfc8b:
                ddc++;
                event(complete(op, {0, c[4], c[5]}));
                break;
            case 0x1002: case 0x1003: case 0x2003: case 0x202f: {
                Bytes p {0};
                if (hostReads) {
                    p.resize(op == 0x1002 ? 65 : 9);
                    if (op == 0x1002) { p[1 + 5] = 0x10; p[1 + 35] = 0x20; }
                    if (op == 0x1003) { p[1] = 0xbf; p[2] = 0xfe; }     // role switch, sniff; no hold nor park
                    if (op == 0x2003) { p[1] = 0x20; p[2] = leFeatures1; }
                    if (op == 0x202f) p = {0, 0xfb, 0x00, 0x48, 0x4f, 0xfb, 0x00, 0x90, 0x42};  // time over the limit
                }
                event(complete(op, p));
                break;
            }
            default:
                event(complete(op, {0}));
        }
    }
    std::vector<Bytes> sent(uint16_t op) const {
        std::vector<Bytes> r;
        for (auto &c : commands) if ((c[0] | c[1] << 8) == op) r.push_back(c);
        return r;
    }
    // the DDC entries sent after the ones of the file
    std::vector<Bytes> extraDDC(int file) const {
        auto all = sent(0xfc8b);
        return std::vector<Bytes>(all.begin() + std::min((size_t)file, all.size()), all.end());
    }
    void bulkOut(const uint8_t *c, size_t n) override {
        if (n != 3u + c[2] || (c[0] | c[1] << 8) != 0xfc09 || c[3] > 3) { fprintf(stderr, "bad secure send\n"); abort(); }
        bool refuse = fragments++ == refuseFragment;
        got[c[3]].insert(got[c[3]].end(), c + 4, c + n);
        bool last = c[3] == 1 && got[1].size() == image.size() - payload;
        const Bytes result {0xff, 5, 0x06, downloadResult, 0x09, 0xfc, 0};
        if (bulkStrays) bulk.push_back({0xff, 2, 0x55, 1});
        if (last && resultOn == ResultBulkBefore) bulk.push_back(result);
        bulk.push_back(complete(0xfc09, {(uint8_t)(refuse ? 0x12 : 0)}));
        if (last && resultOn == ResultBulkAfter) bulk.push_back(result);
        if (last && resultOn == ResultInterrupt) event(result);
    }
    uint64_t nextEventAt() override { return intr.empty() ? 0 : bootAt; }
    bool read(bool interrupt, Bytes &e, IOReturn &status) override {
        g_now += 1000;
        if (interrupt && failTransfer) { e = complete(0xfc05, {0}); status = kIOReturnNotResponding; return true; }
        if (interrupt && flood) { g_now += 100 * 1000000ull; e = {0xff, 2, 0x55, 1}; return true; }
        auto &q = interrupt ? intr : bulk;
        if (q.empty()) return false;
        int &reads = interrupt ? interruptReads : bulkReads;
        if (reads++ == (interrupt ? stallInterrupt : stallBulk)) { e.clear(); status = kUSBHostReturnPipeStalled; return true; }
        // the bootup notification comes when the firmware is up
        if (interrupt && g_now < bootAt) return false;
        e = q.front();
        q.pop_front();
        return true;
    }
};

static int g_settling = 0;
struct Result { bool ok; std::string name; uint64_t ms; std::string status; };

static Result run(FakeChip &chip, BtIntel *bt, bool audioFirst = false, bool hostDefaults = false) {
    IOService client;
    IOUSBHostDevice dev;
    auto hci = new IOUSBHostInterface, audio = new IOUSBHostInterface;
    hci->desc.eps = {{0x81, kUSBInterrupt}, {0x02, kUSBBulk}, {0x82, kUSBBulk}};
    audio->desc.bInterfaceNumber = 1;
    audio->desc.eps = {{0x03, 1}, {0x83, 1}};
    dev.children = {hci, audio};
    if (audioFirst) std::swap(dev.children[0], dev.children[1]);
    auto old = new IOUSBHostInterface;      // of the previous configuration
    old->inactive = true;
    dev.oldChildren = {old};
    dev.settling = g_settling;
    dev.children.insert(dev.children.begin(), old);
    g_chip = &chip;
    g_lateCompletions = 0;
    uint64_t start = g_now;
    Result r {false, "", 0};
    if (bt->initWithDevice(&client, &dev)) {
        r.ok = bt->setup();
        if (hostDefaults) bt->readHostDefaults();
        char name[64];
        bt->getFirmwareName(name, sizeof(name));
        r.name = name;
        char status[128];
        bt->getStatus(status, sizeof(status));
        r.status = status;
    }
    r.ms = (g_now - start) / 1000000;
    bt->release();
    CHECK(g_lateCompletions == 0);
    CHECK(!hci->isOpen(&client));
    CHECK(!old->isOpen(&client));
    old->release();
    hci->release();
    audio->release();
    return r;
}

// ---------------------------------------------------------------- controllers

static Bytes tlvVersion(uint32_t top, uint8_t variant, uint8_t img, uint8_t nn, uint8_t cw, uint8_t yy, uint8_t sbe) {
    uint8_t t0 = (uint8_t)top, t1 = (uint8_t)(top >> 8), t3 = (uint8_t)(top >> 24);
    return {0x10, 4, t0, t1, 0, t3, 0x11, 4, t0, t1, 0, t3, 0x12, 4, 0, 0x37, variant, 0,
            0x1c, 1, img, 0x2d, 3, nn, cw, yy, 0x2f, 1, sbe};
}
// ibt-0041-0041: AX210, type 0x410, step 0
static FakeChip ax210() {
    FakeChip c;
    c.tlv = true;
    c.version = tlvVersion(0x410, 0x17, 1, 1, 2, 3, 1);
    c.operationalVersion = tlvVersion(0x410, 0x17, 3, 0x4b, 0x27, 0x1a, 1);
    c.image = file("ibt-0041-0041.sfi");
    c.payload = 964;
    return c;
}
static FakeChip legacy(uint8_t variant, uint8_t rev, uint8_t fwRev, const char *sfi) {
    FakeChip c;
    c.version = {0x37, variant, rev, 0x06, fwRev, 0, 0, 0, 0};
    c.operationalVersion = {0x37, variant, rev, 0x23, fwRev, 0, 0, 0, 0};
    c.image = file(sfi);
    return c;
}
static int ddcEntries(const char *name) {
    Bytes d = file(name);
    int n = 0;
    for (size_t p = 0; p < d.size(); p += d[p] + 1) n++;
    return n;
}
static void checkRsa(FakeChip &c) {
    CHECK(c.got[0] == slice(c.image, 0, 128));
    CHECK(c.got[3] == slice(c.image, 128, 384));
    CHECK(c.got[2] == slice(c.image, 388, 644));
    CHECK(c.got[1] == slice(c.image, c.payload, c.image.size()));
}

int main() {
    {
        g_case = "AX210 from the bootloader";
        FakeChip c = ax210();
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name == "ibt-0041-0041.sfi");
        CHECK(c.got[0] == slice(c.image, 644, 772));
        CHECK(c.got[3] == slice(c.image, 772, 868));
        CHECK(c.got[2] == slice(c.image, 868, 964));
        CHECK(c.got[1] == slice(c.image, 964, c.image.size()));
        CHECK(c.bootAddr == 0x00100800 && c.ddc == ddcEntries("ibt-0041-0041.ddc") && c.bootloaderResets == 0);
    }
    {
        g_case = "AX210 with unrelated events before every answer";
        FakeChip c = ax210();
        c.strays = 3;
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && c.ddc == ddcEntries("ibt-0041-0041.ddc") && c.bootloaderResets == 0);
    }
    {
        g_case = "AX210 bootloader whose minimum version is the file's";
        FakeChip c = ax210();
        c.version = tlvVersion(0x410, 0x17, 1, 0x4b, 0x27, 0x1a, 1);
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && c.got[1].size() == c.image.size() - 964);
    }
    {
        g_case = "AX210 already running the file's version";
        FakeChip c = ax210();
        c.operational = true;
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && c.fragments == 0 && c.bootAddr == 0xffffffff && c.bootloaderResets == 0);
    }
    {
        g_case = "AX210 running another version: back to the bootloader";
        FakeChip c = ax210();
        c.operational = true;
        c.operationalVersion = tlvVersion(0x410, 0x17, 3, 1, 2, 3, 1);
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && c.fragments == 0 && c.bootloaderResets == 1);
    }
    {
        g_case = "fragment refused";
        FakeChip c = ax210();
        c.refuseFragment = 5;
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && c.fragments == 6 && c.bootloaderResets == 1 && c.bootAddr == 0xffffffff);
    }
    {
        g_case = "firmware rejected by the bootloader";
        FakeChip c = ax210();
        c.downloadResult = 1;
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && c.bootloaderResets == 1 && c.bootAddr == 0xffffffff);
    }
    {
        g_case = "unsupported secure boot engine";
        FakeChip c = ax210();
        c.version = tlvVersion(0x410, 0x17, 1, 1, 2, 3, 2);
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && c.fragments == 0 && r.ms < 1000);
    }
    {
        g_case = "no file for the controller: no name";
        FakeChip c = ax210();
        c.operational = true;
        c.operationalVersion = tlvVersion(0x999, 0x17, 3, 1, 2, 3, 1);
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name.empty());
    }
    {
        g_case = "audio interface first";
        FakeChip c = ax210();
        CHECK(run(c, new IntelBluetoothOpsGen3, true).ok);
    }
    {
        g_case = "endless unrelated events";
        FakeChip c = ax210();
        c.flood = true;
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && r.ms < 2 * HCI_CMD_TIMEOUT);
    }
    {
        g_case = "no answer";
        FakeChip c = ax210();
        c.silent = true;
        CHECK(!run(c, new IntelBluetoothOpsGen3).ok);
    }
    {
        g_case = "failed transfer with data";
        FakeChip c = ax210();
        c.failTransfer = true;
        CHECK(!run(c, new IntelBluetoothOpsGen3).ok);
    }
    {
        g_case = "AX200 (legacy version, through Gen3)";
        FakeChip c = legacy(0x14, 1, 3, "ibt-20-1-3.sfi");
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name == "ibt-20-1-3.sfi" && c.bootAddr == 0x00024800);
        checkRsa(c);
        CHECK(c.ddc == ddcEntries("ibt-20-1-3.ddc"));
    }
    {
        g_case = "8265";
        FakeChip c = legacy(0x0c, 0, 0, "ibt-12-16.sfi");
        c.devRevid = 16;
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name == "ibt-12-16.sfi" && c.bootAddr == 0x00040800);
        checkRsa(c);
    }
    for (bool wrong : {false, true}) {
        g_case = wrong ? "7265, patch command refused" : "7265";
        FakeChip c;
        c.gen1 = true;
        c.version = {0x37, 0x08, 0x10, 0x01, 0x10, 0x03, 0x11, 0x0e, 0};
        c.script = file("ibt-hw-37.8.10-fw-1.10.3.11.e.bseq");
        c.wrongPatchAnswer = wrong;
        Result r = run(c, new IntelBluetoothOpsGen1);
        CHECK(r.ok && !c.mfgExits.empty());
        CHECK(!c.mfgExits.empty() && c.mfgExits[0] == (wrong ? 1 : 2));
        CHECK(wrong ? c.scriptPos < c.script.size() : c.scriptPos == c.script.size());
        CHECK(r.name == (wrong ? "" : "ibt-hw-37.8.10-fw-1.10.3.11.e.bseq"));
    }
    {
        g_case = "interfaces of the previous configuration";
        g_settling = 3;
        FakeChip c = ax210();
        CHECK(run(c, new IntelBluetoothOpsGen3).ok);
        g_settling = 1000;
        FakeChip d = ax210();
        Result r = run(d, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && r.ms < 2000 && d.commands.empty());
        g_settling = 0;
    }
    // ---- AX201 whose firmware is running, and what the registry says of it
    for (auto answer : {FakeChip::Normal, FakeChip::Refused, FakeChip::OddSize}) {
        FakeChip c = legacy(0x13, 0, 4, "ibt-19-0-4.sfi");
        c.operational = true;
        c.newVersion = answer;
        const uint8_t *build = nullptr;     // Write Boot Params: address (4), build number, week, year
        for (size_t p = 0; p < c.image.size(); p += 3 + c.image[p + 2])
            if (c.image[p] == 0x0e && c.image[p + 1] == 0xfc) { build = &c.image[p + 7]; break; }
        c.operationalVersion = {0x37, 0x13, 0, 0x23, 4, build[0], build[1], build[2], 0};
        g_case = "AX201 running the file's version";
        FakeChip same = c;
        Result r = run(same, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name == "ibt-19-0-4.sfi" && r.status == "already running: ibt-19-0-4.sfi" && same.bootloaderResets == 0);
        g_case = "AX201 running another version";
        FakeChip other = c;
        other.operationalVersion[5] ^= 1;
        r = run(other, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && r.status == "replacing the running firmware: ibt-19-0-4.sfi" && other.bootloaderResets == 1);
        g_case = "AX201 running, file not in the kext";
        FakeChip missing = c;
        missing.operationalVersion[2] = 5;
        r = run(missing, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name.empty() && r.status == "already running, file not in the kext: ibt-19-5-4.sfi" && missing.bootloaderResets == 0);
    }
    for (bool same : {true, false}) {
        g_case = "AX201 whose running firmware reports another revision (kernel bug 215187)";
        FakeChip c = legacy(0x13, 16, 4, "ibt-19-16-4.sfi");
        const Bytes image = c.image;
        const uint8_t *build = nullptr;
        for (size_t p = 0; p < image.size(); p += 3 + image[p + 2])
            if (image[p] == 0x0e && image[p + 1] == 0xfc) { build = &image[p + 7]; break; }
        c.operationalVersion = {0x37, 0x13, 16, 0x23, 0, (uint8_t)(build[0] ^ !same), build[1], build[2], 0};
        FakeChip cold = c;
        Result r = run(cold, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.status == "loaded: ibt-19-16-4.sfi" && cold.fragments > 0);
        c.operational = true;
        r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && c.bootloaderResets == 0 && c.fragments == 0 && r.name == (same ? "ibt-19-16-4.sfi" : ""));
        CHECK(r.status == (same ? "already running: ibt-19-16-4.sfi"
                                : "already running another version, a full shutdown loads the one of the kext: ibt-19-16-4.sfi"));
    }
    {
        g_case = "status after loading";
        FakeChip c = legacy(0x13, 0, 4, "ibt-19-0-4.sfi");
        CHECK(run(c, new IntelBluetoothOpsGen3).status == "loaded: ibt-19-0-4.sfi");
        FakeChip d = ax210();
        CHECK(run(d, new IntelBluetoothOpsGen3).status == "loaded: ibt-0041-0041.sfi");
        FakeChip e = legacy(0x13, 0, 4, "ibt-19-0-4.sfi");
        e.version[2] = 5;
        Result r = run(e, new IntelBluetoothOpsGen3);
        CHECK(!r.ok && r.status == "no firmware, file not in the kext: ibt-19-5-4.sfi");
        FakeChip f = ax210();
        f.silent = true;
        CHECK(run(f, new IntelBluetoothOpsGen3).status == "the controller does not answer");
    }
    // ---- USB errors and events in other places than usual
    for (int at : {0, 1, 5}) {
        g_case = "stalled interrupt endpoint";
        FakeChip c = ax210();
        c.stallInterrupt = at;
        CHECK(run(c, new IntelBluetoothOpsGen3).ok && c.bootloaderResets == 0);
        g_case = "stalled bulk endpoint";
        FakeChip d = ax210();
        d.stallBulk = at;
        CHECK(run(d, new IntelBluetoothOpsGen3).ok && d.bootloaderResets == 0);
    }
    {
        g_case = "empty transfers between the events";
        FakeChip c = ax210();
        c.emptyTransfers = true;
        CHECK(run(c, new IntelBluetoothOpsGen3).ok);
        g_case = "unrelated events on the bulk endpoint";
        FakeChip d = ax210();
        d.bulkStrays = true;
        d.refuseFragment = 5;
        CHECK(!run(d, new IntelBluetoothOpsGen3).ok && d.fragments == 6);
        FakeChip e = ax210();
        e.bulkStrays = true;
        CHECK(run(e, new IntelBluetoothOpsGen3).ok && e.bulk.empty());
    }
    for (auto on : {FakeChip::ResultBulkBefore, FakeChip::ResultBulkAfter})
        for (uint8_t result : {0, 1}) {
            g_case = "result of the download on the bulk endpoint";
            FakeChip c = ax210();
            c.resultOn = on;
            c.downloadResult = result;
            CHECK(run(c, new IntelBluetoothOpsGen3).ok == (result == 0) && c.bootloaderResets == result);
        }
    {
        g_case = "refused Read Version";
        FakeChip c = ax210();
        c.refuseOpcode = 0xfc05;
        CHECK(run(c, new IntelBluetoothOpsGen3).status == "already running, version not understood");
        g_case = "7265 with unrelated events before every answer";
        FakeChip d;
        d.gen1 = true;
        d.version = {0x37, 0x08, 0x10, 0x01, 0x10, 0x03, 0x11, 0x0e, 0};
        d.script = file("ibt-hw-37.8.10-fw-1.10.3.11.e.bseq");
        d.strays = 1;
        CHECK(run(d, new IntelBluetoothOpsGen1).ok && d.scriptPos == d.script.size() && !d.mfgExits.empty() && d.mfgExits[0] == 2);
    }
    // ---- what Linux configures after booting the firmware
    const int ddcFile = ddcEntries("ibt-0041-0041.ddc");
    {
        g_case = "firmware that takes 3 s to boot";
        FakeChip c = ax210();
        c.bootDelay = 3000;
        CHECK(run(c, new IntelBluetoothOpsGen3).ok && c.bootloaderResets == 0);
        g_case = "firmware that takes 6 s to boot";
        FakeChip d = ax210();
        d.bootDelay = 6000;
        CHECK(!run(d, new IntelBluetoothOpsGen3).ok);
    }
    {
        g_case = "no ACPI tables: nothing else is sent";
        FakeChip c = ax210();
        CHECK(run(c, new IntelBluetoothOpsGen3).ok);
        CHECK(c.extraDDC(ddcFile).empty() && c.sent(0xfe25).empty() && c.sent(0xfe0b).empty() && c.sent(0xfc0a).empty());
    }
    const Acpi brds0 {0, {0x12, 1, 0x50, 0x48, 0x40, 0x38, 0x30, 0x28}};
    const Acpi ppag {1, {0x12, 0x07}};
    const std::vector<Bytes> legacySar {
        {0x8b, 0xfc, 4, 3, 0x31, 0x01, 0x0a}, {0x8b, 0xfc, 4, 3, 0x32, 0x01, 0x0a}, {0x8b, 0xfc, 4, 3, 0x33, 0x01, 0x05},
        {0x8b, 0xfc, 6, 5, 0x37, 0x01, 0x0a, 9, 8}, {0x8b, 0xfc, 6, 5, 0x38, 0x01, 0x0a, 9, 8},
        {0x8b, 0xfc, 6, 5, 0x3b, 0x01, 0x0a, 9, 8}, {0x8b, 0xfc, 6, 5, 0x3c, 0x01, 0x0a, 9, 8}};
    {
        g_case = "SAR revision 0 and PPAG";
        g_acpi = {{"BRDS", brds0}, {"PPAG", ppag}};
        FakeChip c = ax210();
        CHECK(run(c, new IntelBluetoothOpsGen3).ok);
        CHECK(c.extraDDC(ddcFile) == legacySar);
        CHECK(c.sent(0xfe0b) == std::vector<Bytes>({{0x0b, 0xfe, 4, 3, 0, 0, 0}}) && c.sent(0xfe25).empty());
        g_case = "-ibtnoacpi";
        g_bootArgs = "-v -ibtnoacpi";
        FakeChip d = ax210();
        CHECK(run(d, new IntelBluetoothOpsGen3).ok && d.extraDDC(ddcFile).empty() && d.sent(0xfe0b).empty());
        g_bootArgs = "";
        g_case = "SAR and PPAG with the firmware already running";
        FakeChip e = ax210();
        e.operational = true;
        CHECK(run(e, new IntelBluetoothOpsGen3).ok && e.sent(0xfc8b).empty() && e.sent(0xfe0b).empty());
    }
    {
        g_case = "SAR refused by the controller: no PPAG";
        g_acpi = {{"BRDS", {1, {0x07, 1}, {0x12, 1, 0, 1, 2, 3, 4, 5, 6, 7}}}, {"PPAG", ppag}};
        FakeChip c = ax210();   // type 0x910: the mutual SAR ends with 0xfe25
        c.version = tlvVersion(0x910, 0x17, 1, 1, 2, 3, 1);
        c.version[2] = 0x10; c.version[3] = 0x04; c.version[5] = 0;     // CNVi 0x410, CNVr 0x910
        c.version[8] = 0x10; c.version[9] = 0x04;
        c.refuseOpcode = 0xfc8b;
        CHECK(run(c, new IntelBluetoothOpsGen3).ok && c.sent(0xfe0b).empty());
    }
    for (int bad = 0; bad < 4; bad++) {
        g_case = "tables that are not valid or not enabled";
        const Acpi tables[] = {{0, {0x12, 1, 0x50}}, {5, {0x12, 1, 1, 1, 1, 1, 1, 1}}, {0, {0x12, 1, 1, {1}, 1, 1, 1, 1}}, {0, {0x12, 0, 1, 1, 1, 1, 1, 1}}};
        g_acpi = {{"BRDS", tables[bad]}, {"PPAG", ppag}};
        FakeChip c = ax210();
        CHECK(run(c, new IntelBluetoothOpsGen3).ok && c.extraDDC(ddcFile).empty());
        CHECK(c.sent(0xfe0b).size() == (bad == 3 ? 1 : 0));     // the gain only without limits to apply
    }
    for (int bad = 0; bad < 4; bad++) {
        g_case = "PPAG of another domain, disabled or malformed";
        const Acpi tables[] = {{1, {0x07, 3}}, {1, {0x12, 4}}, {1, 2}, {1, {0x12}}};
        g_acpi = {{"PPAG", tables[bad]}};
        FakeChip c = ax210();
        CHECK(run(c, new IntelBluetoothOpsGen3).ok && c.sent(0xfe0b).empty());
    }
    {
        g_case = "Gale Peak: DSBR, mutual SAR revision 1";
        g_acpi = {{"BRDS", {1, {0x07, 1}, {0x12, 1, 0, 0x60, 0x50, 0x48, 0x40, 0x38, 0x30, 0x28}}}};
        FakeChip c = ax210();
        c.version = tlvVersion(0x02000910, 0x1c, 1, 1, 2, 3, 1);
        c.operationalVersion = tlvVersion(0x02000910, 0x1c, 3, 1, 2, 3, 1);
        c.image = file("ibt-0291-0291.sfi");
        Result r = run(c, new IntelBluetoothOpsGen3);
        CHECK(r.ok && r.name == "ibt-0291-0291.sfi");
        CHECK(c.sent(0xfc0a) == std::vector<Bytes>({{0x0a, 0xfc, 2, 0, 0}}));
        CHECK(c.extraDDC(ddcEntries("ibt-0291-0291.ddc")) == std::vector<Bytes>({
            {0x8b, 0xfc, 4, 3, 0x9e, 0x01, 1}, {0x8b, 0xfc, 4, 3, 0x9f, 0x01, 0x60}, {0x8b, 0xfc, 4, 3, 0xa0, 0x01, 0x50},
            {0x8b, 0xfc, 4, 3, 0xa1, 0x01, 0x48}, {0x8b, 0xfc, 4, 3, 0xa2, 0x01, 0x40}, {0x8b, 0xfc, 4, 3, 0xa3, 0x01, 0x05}}));
        CHECK(c.sent(0xfe25) == std::vector<Bytes>({{0x25, 0xfe, 1, 1}}));
        g_case = "DSBR refused: the setup goes on";
        c = ax210();
        c.version = tlvVersion(0x02000910, 0x1c, 1, 1, 2, 3, 1);
        c.operationalVersion = tlvVersion(0x02000910, 0x1c, 3, 1, 2, 3, 1);
        c.image = file("ibt-0291-0291.sfi");
        c.refuseOpcode = 0xfc0a;
        CHECK(run(c, new IntelBluetoothOpsGen3).ok);
    }
    g_acpi.clear();
    {
        g_case = "host defaults";
        FakeChip c = ax210();
        c.hostReads = true;
        CHECK(run(c, new IntelBluetoothOpsGen3, false, true).ok && ibtHostDefaultsReady);
        CHECK(ibtHostDefaults.linkPolicy == 5 && ibtHostDefaults.leTxLen == 251 && ibtHostDefaults.leTxTime == 17040 && ibtHostDefaults.lePhys == 7);
        g_case = "host defaults, AX200: no Coded PHY";
        FakeChip d = legacy(0x14, 1, 3, "ibt-20-1-3.sfi");
        d.hostReads = true;
        CHECK(run(d, new IntelBluetoothOpsGen3, false, true).ok && ibtHostDefaultsReady && ibtHostDefaults.lePhys == 3);
        g_case = "host defaults, controller that does not answer them";
        FakeChip e = ax210();
        CHECK(run(e, new IntelBluetoothOpsGen3, false, true).ok && !ibtHostDefaultsReady);
    }
    printf("driver: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
