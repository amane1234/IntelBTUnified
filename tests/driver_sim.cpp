// Runs the firmware driver of src/driver (USBDeviceController, BtIntel, IntelBluetoothOpsGen1/2/3, unmodified) on the
// host against a simulated Intel controller at the USB level, with real firmware files of fw/. ASan/LSan check the
// buffers and the references.
//
//   make -C tests            VERBOSE=1 ./build/driver_sim prints the driver's log

#include "IntelBluetoothOpsGen1.hpp"
#include "IntelBluetoothOpsGen2.hpp"
#include "IntelBluetoothOpsGen3.hpp"
#include "FwData.h"
#include <deque>

bool g_verbose = getenv("VERBOSE") != nullptr;
uint64_t g_now = 1;
int gIOServicePlane;
int g_lateCompletions;
ChipPort *g_chip;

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
    bool wrongPatchAnswer = false, flood = false, failTransfer = false, silent = false;

    // what happened
    Bytes got[4];               // secure send data by fragment type
    int fragments = 0, ddc = 0, bootloaderResets = 0;
    uint32_t bootAddr = 0xffffffff;
    std::vector<int> mfgExits;
    size_t scriptPos = 0;
    std::deque<Bytes> intr, bulk;

    void event(Bytes e) {
        for (int i = 0; i < strays; i++) intr.push_back(i % 2 ? Bytes{0xff, 2, 0x55, 1} : Bytes{0x0e, 4, 1, 0x34, 0x12, 0});
        intr.push_back(e);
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
            default:
                event(complete(op, {0}));
        }
    }
    void bulkOut(const uint8_t *c, size_t n) override {
        if (n != 3u + c[2] || (c[0] | c[1] << 8) != 0xfc09 || c[3] > 3) { fprintf(stderr, "bad secure send\n"); abort(); }
        bool refuse = fragments++ == refuseFragment;
        got[c[3]].insert(got[c[3]].end(), c + 4, c + n);
        bulk.push_back(complete(0xfc09, {(uint8_t)(refuse ? 0x12 : 0)}));
        if (c[3] == 1 && got[1].size() == image.size() - payload)
            event({0xff, 5, 0x06, downloadResult, 0x09, 0xfc, 0});
    }
    bool read(bool interrupt, Bytes &e, IOReturn &status) override {
        g_now += 1000;
        if (interrupt && failTransfer) { e = complete(0xfc05, {0}); status = kIOReturnNotResponding; return true; }
        if (interrupt && flood) { g_now += 100 * 1000000ull; e = {0xff, 2, 0x55, 1}; return true; }
        auto &q = interrupt ? intr : bulk;
        if (q.empty()) return false;
        e = q.front();
        q.pop_front();
        return true;
    }
};

struct Result { bool ok; std::string name; uint64_t ms; };

static Result run(FakeChip &chip, BtIntel *bt, bool audioFirst = false) {
    IOService client;
    IOUSBHostDevice dev;
    auto hci = new IOUSBHostInterface, audio = new IOUSBHostInterface;
    hci->desc.eps = {{0x81, kUSBInterrupt}, {0x02, kUSBBulk}, {0x82, kUSBBulk}};
    audio->desc.bInterfaceNumber = 1;
    audio->desc.eps = {{0x03, 1}, {0x83, 1}};
    dev.children = {hci, audio};
    if (audioFirst) std::swap(dev.children[0], dev.children[1]);
    g_chip = &chip;
    g_lateCompletions = 0;
    uint64_t start = g_now;
    Result r {false, "", 0};
    if (bt->initWithDevice(&client, &dev)) {
        r.ok = bt->setup();
        char name[64];
        bt->getFirmwareName(name, sizeof(name));
        r.name = name;
    }
    r.ms = (g_now - start) / 1000000;
    bt->release();
    CHECK(g_lateCompletions == 0);
    CHECK(!hci->isOpen(&client));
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
    printf("driver: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
