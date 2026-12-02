#include "net/observer_demo_recording.h"

#include <cassert>
#include <iterator>
#include <fstream>

namespace {
using Writer = V12::ObserverDemoRecording;
using Ghost = Writer::GhostRecord;
using Op = Ghost::Operation;

uint32_t u32(std::span<const uint8_t> bytes, size_t offset) {
    assert(offset + 4 <= bytes.size());
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= uint32_t{bytes[offset + i]} << (8 * i);
    return value;
}

struct Packet {
    std::vector<Ghost> ghosts;
    V12BitWriter bits;

    explicit Packet(uint32_t ack) {
        bits.writeUnsigned(1, 25); // transport prefix
        bits.writeUnsigned(0, 2);  // no rate change
        bits.writeUnsigned(ack, 32);
        bits.writeUnsigned(0x496, 11); // sentinel header/event/ghost-section prefix
    }

    void add(unsigned id, Op op, uint32_t payload) {
        const unsigned begin = bits.sizeBits();
        bits.writeFlag(true);
        bits.writeUnsigned(id, 4);
        bits.writeFlag(op == Op::Delete);
        if (op != Op::Delete) bits.writeUnsigned(payload, 9);
        ghosts.push_back({id, begin, static_cast<unsigned>(bits.sizeBits()), op});
    }
    void finish() { bits.writeFlag(false); }
};

void submit(Writer& recorder, const Packet& packet) {
    recorder.livePacket(packet.bits.data(), 25, {}, {}, {}, {}, 5, true, 0, 0,
                        false, true, false, false, true, 90, packet.ghosts);
}

void checkPacket(std::span<const uint8_t> bytes, unsigned seq, uint32_t ack,
                 std::initializer_list<std::pair<unsigned, unsigned>> expected) {
    V12BitStream input(bytes.data(), bytes.size());
    assert(input.readUnsigned(25) == (1u | (seq << 2)));
    assert(input.readUnsigned(2) == 0);
    assert(input.readUnsigned(32) == ack);
    assert(input.readUnsigned(11) == 0x496);
    for (auto [id, payload] : expected) {
        assert(input.readFlag());
        assert(input.readUnsigned(4) == id);
        assert(input.readFlag() == (payload == 0));
        if (payload) assert(input.readUnsigned(9) == payload);
    }
    assert(!input.readFlag() && !input.failed());
}
}

int main() {
    namespace fs = std::filesystem;
    auto tmp = (fs::temp_directory_path() / "torch-native-recording.XXXXXX").string();
    assert(mkdtemp(tmp.data()));
    const auto filename = (fs::path(tmp) / "recording.rec").string();
    Writer recorder;

    // Seed metadata only. This deliberately tiny fixture exercises the native
    // writer's timeline, not the startup assets of an actual mission.
    std::array<std::array<unsigned, 3>, 5> dbs;
    const std::array<std::array<unsigned, 4>, 5> ghosts{{{1,0,0,0},{2,0,0,0},{3,0,0,0},{4,0,0,0},{5,0,0,0}}};
    Packet seed(77);
    for (unsigned i = 0; i < dbs.size(); ++i) {
        const unsigned begin = seed.bits.sizeBits();
        seed.bits.writeFlag(true);
        seed.bits.writeUnsigned(i + 1, 11);
        seed.bits.writeUnsigned(0, 7);
        seed.bits.writeUnsigned(i, 11);
        seed.bits.writeUnsigned(dbs.size(), 12);
        dbs[i] = {i + 1, begin, static_cast<unsigned>(seed.bits.sizeBits())};
    }
    recorder.livePacket(seed.bits.data(), 25, {}, {}, dbs, ghosts, 5, true, 0, 1,
                        true, true, false, false, true, 90);

    Packet preRoll(97);
    preRoll.add(1, Op::Update, 301);
    preRoll.add(6, Op::Delete, 0); // unscoped: omit this operation, not the packet
    preRoll.add(7, Op::Create, 147);
    preRoll.add(2, Op::Delete, 0); // present in the initial seed: keep
    preRoll.finish();
    submit(recorder, preRoll);

    // A capture cannot be passed off as legacy by changing build metadata or
    // only the file tag. A rejected attempt must not consume the modern seed.
    assert(T2Version::selectBuild(24834));
    assert(!V12::supportsNativeRecordingTarget());
    assert(!recorder.start(filename, "Katabatic", 0x12345678, 0));
    assert(!recorder.recording() && recorder.ready() && !fs::exists(filename));
    T2Version::set(25034, 0x00300004u, 0xae);
    assert(!recorder.start(filename, "Katabatic", 0x12345678, 0));
    T2Version::set(24834, V12::NativeRecordingTag, 0x8c);
    assert(!recorder.start(filename, "Katabatic", 0x12345678, 0));
    assert(T2Version::selectBuild(25034));
    assert(V12::supportsNativeRecordingTarget());
    assert(recorder.start(filename, "Katabatic", 0x12345678, 0));
    std::array<uint8_t, 64> actualMove{};
    actualMove[0] = 32;
    actualMove[60] = 1;
    recorder.liveMove(actualMove, 98);
    recorder.liveMove(actualMove, 99);

    Packet after(99);
    after.add(2, Op::Delete, 0); // already gone: omit
    after.add(6, Op::Create, 239);
    after.add(7, Op::Delete, 0); // real delete, matching its pre-roll create
    after.finish();
    submit(recorder, after);
    assert(recorder.stop(0) == filename);

    std::ifstream stream(filename, std::ios::binary);
    const std::vector<uint8_t> file{std::istreambuf_iterator<char>{stream}, {}};
    assert(u32(file, 18) == V12::NativeRecordingTag);
    const auto compressed = u32(file, 26) + 30;
    assert(compressed < file.size() && u32(file, 22) == 64);
    V12BitStream startBlock(file.data() + 30, compressed - 30, 1024);
    assert(startBlock.readUnsigned(32) == dbs.size());
    for (unsigned i = 0; i < dbs.size(); ++i) {
        assert(startBlock.readFlag() && startBlock.readFlag()); // entry and changed datablock
        assert(startBlock.readUnsigned(11) == i + 1);
        assert(startBlock.readUnsigned(7) == 0);
        assert(startBlock.readUnsigned(11) == 0 && startBlock.readUnsigned(12) == 0);
    }
    assert(!startBlock.readFlag() && !startBlock.failed());

    std::array<uint8_t, 2048> unpacked{};
    z_stream inflater{};
    assert(inflateInit2(&inflater, -MAX_WBITS) == Z_OK);
    inflater.next_in = const_cast<uint8_t*>(file.data() + compressed);
    inflater.avail_in = file.size() - compressed;
    inflater.next_out = unpacked.data();
    inflater.avail_out = unpacked.size();
    assert(inflate(&inflater, Z_FINISH) == Z_STREAM_END);
    assert(inflateEnd(&inflater) == Z_OK);

    std::span<const uint8_t> timeline(unpacked.data(), inflater.total_out);
    const auto block = [&](unsigned kind) {
        assert(timeline.size() >= 2);
        const unsigned header = timeline[0] | (timeline[1] << 8);
        const unsigned size = header & 4095;
        assert((header >> 12) == kind && timeline.size() >= 2 + size);
        const auto data = timeline.subspan(2, size);
        timeline = timeline.subspan(2 + size);
        return data;
    };
    checkPacket(block(0), 1, 0, {{1,301},{7,147},{2,0}});
    assert(block(3).size() == 8);
    for (unsigned i = 0; i < 2; ++i) {
        const auto move = block(2);
        assert(move.size() == 64 && move[0] == 32 && move[60] == 1 && u32(move, 48) == i);
    }
    checkPacket(block(0), 2, 1, {{6,239},{7,0}});
    assert(block(3).size() == 8 && timeline.empty());
    fs::remove_all(tmp);
}
