#include "render/terrain_clip.h"
#include "game/hud_clock.h"
#include "fs/asset_policy.h"
#include "net/v12_bitstream.h"
#include "net/v12_protocol.h"
#include "net/v12_registry.h"
#include "net/v12_events.h"
#include "net/v12_datablocks.h"
#include "net/v12_ghosts.h"
#include "game/link_beam.h"
#include "net/v12_ghost_packet.h"

#include <cstring>
#include <cassert>
#include <cmath>

int main() {
    using TorchAssets::isOriginalRuntimePath;

    V12BitWriter linearImpactWriter;
    linearImpactWriter.writeFlag(true);
    linearImpactWriter.writeUnsigned(7, 11); // projectile datablock
    linearImpactWriter.writeFlag(false);     // no source ghost
    linearImpactWriter.writeFlag(false);     // non-full update: impact point follows
    linearImpactWriter.writeUnsigned(3, 2);  // uncompressed point
    linearImpactWriter.writeUnsigned(0x3f800000, 32);
    linearImpactWriter.writeUnsigned(0x40000000, 32);
    linearImpactWriter.writeUnsigned(0x40400000, 32);
    linearImpactWriter.writeUnsigned(16384, 15); // phi = 0, normal points up
    linearImpactWriter.writeUnsigned(8192, 14);  // theta = 0
    linearImpactWriter.writeFlag(true); // endedWithDecal
    V12BitStream linearImpactStream(linearImpactWriter.data().data(),
                                     linearImpactWriter.data().size());
    V12::PlayerGhostState linearState;
    std::vector<V12::ProjectileImpact> linearImpacts;
    assert(V12::readGhostPayload(linearImpactStream, 19, false, {}, &linearState,
                                 &linearImpacts));
    assert(linearImpacts.size() == 1 && linearImpacts[0].hasDatablock &&
           linearImpacts[0].datablockId == 7 && linearImpacts[0].endedWithDecal);
    assert(std::fabs(linearImpacts[0].position.x - 1.0f) < 0.001f &&
           std::fabs(linearImpacts[0].position.y - 2.0f) < 0.001f &&
           std::fabs(linearImpacts[0].position.z - 3.0f) < 0.001f &&
           linearImpacts[0].normal.y > 0.99f);

    assert(isOriginalRuntimePath("shapes/bioderm_light.dts"));
    assert(isOriginalRuntimePath("interiors/base.dif"));
    assert(isOriginalRuntimePath("missions/riverdance.mis"));
    assert(isOriginalRuntimePath("textures/shell/button.png"));
    assert(isOriginalRuntimePath("textures/lush/terrain.tga"));
    assert(isOriginalRuntimePath("textures/lush/terrain.dds"));
    assert(isOriginalRuntimePath("scripts/server.cs"));
    assert(isOriginalRuntimePath("recordings/sample.rec"));
    assert(isOriginalRuntimePath("shapes/bioderm_light"));
    assert(isOriginalRuntimePath("textures/terrain/LushWorld.RockLight"));
    assert(isOriginalRuntimePath("textures/skins/horde.lbioderm"));
    assert(isOriginalRuntimePath("textures/skins/horde.hfemale"));
    assert(!isOriginalRuntimePath("textures/skins/horde.lbioderm.exe"));
    assert(isOriginalRuntimePath("interiors/@sbunk2.dif/sbunk2.lighting.bin"));
    assert(isOriginalRuntimePath("shapes/@borg19.dts/borg19.tree.json"));
    assert(isOriginalRuntimePath("@BORG16.DTS/BORG16.TREE.JSON"));
    assert(!isOriginalRuntimePath("shapes/@borg19.dts/other.tree.json"));
    assert(!isOriginalRuntimePath("converted/@borg19.dts/borg19.tree.json"));
    assert(!isOriginalRuntimePath("shapes/borg19.tree.json"));

    assert(!isOriginalRuntimePath("shapes/bioderm_light.glb"));
    assert(isOriginalRuntimePath("@weapon_disc.dts/weapon_disc.glb"));
    assert(isOriginalRuntimePath("shapes/@oldwoodbranch2c.dts/oldwoodbranch2c.glb"));
    assert(!isOriginalRuntimePath("@weapon_disc.dts/unrelated.glb"));
    assert(!isOriginalRuntimePath("converted/@weapon_disc.dts/weapon_disc.glb"));
    assert(!isOriginalRuntimePath("generated/font.ttf"));
    assert(!isOriginalRuntimePath("cache/converted.mesh"));

    const uint8_t packed[] = {0xb5, 0x01};
    V12BitStream bits(packed, sizeof(packed));
    assert(bits.readUnsigned(4) == 5);
    assert(bits.readFlag());
    assert(bits.readSigned(3) == -1);
    assert(bits.position() == 8);
    assert(bits.readRange(10, 13) == 11);

    V12BitWriter floatWriter;
    floatWriter.writeUnsigned(0x3f800000u, 32);
    V12BitStream floatStream(floatWriter.data().data(), floatWriter.data().size());
    assert(floatStream.readF32() == 1.0f);
    V12BitWriter normalizedWriter;
    normalizedWriter.writeUnsigned(3, 3);
    V12BitStream normalizedStream(normalizedWriter.data().data(), normalizedWriter.data().size());
    assert(normalizedStream.readFloat(3) == 3.0f / 7.0f);
    V12BitWriter signedNormalizedWriter;
    signedNormalizedWriter.writeUnsigned(1, 1);
    V12BitStream signedNormalizedStream(signedNormalizedWriter.data().data(), signedNormalizedWriter.data().size());
    assert(signedNormalizedStream.readSignedFloat(1) == 1.0f);
    V12BitWriter pointWriter;
    pointWriter.writeUnsigned(0x3f800000u, 32);
    pointWriter.writeUnsigned(0x40000000u, 32);
    pointWriter.writeUnsigned(0x40400000u, 32);
    V12BitStream pointStream(pointWriter.data().data(), pointWriter.data().size());
    const V12Vec3 point = pointStream.readPoint3F();
    assert(point.x == 1.0f && point.y == 2.0f && point.z == 3.0f);
    V12BitWriter compressedPointWriter;
    compressedPointWriter.writeUnsigned(0, 2); // 16-bit deltas
    compressedPointWriter.writeFlag(false); compressedPointWriter.writeUnsigned(100, 15);
    compressedPointWriter.writeFlag(true); compressedPointWriter.writeUnsigned(200, 15);
    compressedPointWriter.writeFlag(false); compressedPointWriter.writeUnsigned(300, 15);
    V12BitStream compressedPointStream(compressedPointWriter.data().data(),
                                       compressedPointWriter.data().size());
    const V12Vec3 compressedPoint = compressedPointStream.readCompressedPoint({1, 2, 3});
    assert(compressedPoint.x == 2.0f && compressedPoint.y == 0.0f &&
           compressedPoint.z == 6.0f);

    V12BitWriter textWriter;
    textWriter.writeFlag(false); // raw, uncompressed Huffman buffer
    textWriter.writeUnsigned(2, 8);
    textWriter.writeUnsigned('T', 8);
    textWriter.writeUnsigned('2', 8);
    V12BitStream textStream(textWriter.data().data(), textWriter.data().size());
    assert(textStream.readHuffmanString() == "T2");

    V12BitWriter compressedTextWriter;
    assert(compressedTextWriter.writeHuffmanString("Tribes 2 observer"));
    V12BitStream compressedTextStream(compressedTextWriter.data().data(), compressedTextWriter.data().size());
    assert(compressedTextStream.readHuffmanString() == "Tribes 2 observer");
    assert(!compressedTextWriter.writeHuffmanString(std::string(256, 'x')));

    V12::ProtocolState sender(1);
    V12::ProtocolState receiver(1);
    const auto sent = sender.buildClientPacket({});
    V12BitStream sentStream(sent.data(), sent.size());
    V12::DnetHeader sentHeader;
    assert(V12::readDnetHeader(sentStream, sentHeader));
    assert(receiver.processReceived(sentHeader).accepted);
    V12::ServerPacketOptions response;
    const auto acknowledged = receiver.buildServerPacket(response);
    V12BitStream acknowledgedStream(acknowledged.data(), acknowledged.size());
    V12::DnetHeader acknowledgedHeader;
    assert(V12::readDnetHeader(acknowledgedStream, acknowledgedHeader));
    const auto ackResult = sender.processReceived(acknowledgedHeader);
    assert(ackResult.accepted && !ackResult.acknowledgements.empty() &&
           ackResult.acknowledgements.front().acknowledged);

    V12BitWriter sharedStringWriter;
    sharedStringWriter.writeFlag(false);
    sharedStringWriter.writeHuffmanString("Player");
    sharedStringWriter.writeFlag(true);
    sharedStringWriter.writeUnsigned(3, 8);
    sharedStringWriter.writeHuffmanString("yer");
    V12BitStream sharedStringStream(sharedStringWriter.data().data(),
                                    sharedStringWriter.data().size());
    sharedStringStream.setStringBuffer(true);
    assert(sharedStringStream.readString() == "Player");
    assert(sharedStringStream.readString() == "Player");
    assert(!sharedStringStream.failed());

    V12BitWriter netStringWriter;
    assert(netStringWriter.writeNetString("RemoteCommand"));
    V12BitStream netStringStream(netStringWriter.data().data(), netStringWriter.data().size());
    assert(netStringStream.unpackNetString() == "RemoteCommand");

    V12BitStream truncated(packed, sizeof(packed));
    assert(truncated.readUnsigned(17) == 0);
    assert(truncated.failed());

    auto writeShapeBase = [](V12BitWriter& w) {
        w.writeFlag(false); w.writeHuffmanString("");
        for (int i = 0; i < 9; ++i) w.writeFlag(false);
        w.writeHuffmanString(""); w.writeFlag(false); w.writeFlag(false);
        w.writeHuffmanString(""); w.writeHuffmanString("");
        for (int i = 0; i < 6; ++i) w.writeFlag(false);
        for (int i = 0; i < 4; ++i) w.writeFlag(false);
        for (int i = 0; i < 3; ++i) w.writeFlag(false);
        w.writeUnsigned(0, 32); w.writeFlag(false);
        for (int i = 0; i < 8; ++i) w.writeFlag(false);
    };
    V12BitWriter gameBase;
    gameBase.writeFlag(true); // sentinel after the zero-bit GameBaseData payload
    V12BitStream gameBaseStream(gameBase.data().data(), gameBase.data().size());
    assert(V12::readDataBlockPayload(gameBaseStream, 18));
    assert(gameBaseStream.readFlag() && !gameBaseStream.failed());

    V12BitWriter shapeBaseWriter;
    writeShapeBase(shapeBaseWriter); shapeBaseWriter.writeFlag(true);
    V12BitStream shapeBaseStream(shapeBaseWriter.data().data(), shapeBaseWriter.data().size());
    assert(V12::readDataBlockPayload(shapeBaseStream, 37));
    assert(shapeBaseStream.readFlag() && !shapeBaseStream.failed());

    V12BitWriter shapeMetadataWriter;
    shapeMetadataWriter.writeFlag(false);
    shapeMetadataWriter.writeHuffmanString("shapes/native.dts");
    for (int i = 0; i < 9; ++i) shapeMetadataWriter.writeFlag(false);
    shapeMetadataWriter.writeHuffmanString("");
    shapeMetadataWriter.writeFlag(false); shapeMetadataWriter.writeFlag(false);
    shapeMetadataWriter.writeHuffmanString("");
    shapeMetadataWriter.writeHuffmanString("");
    for (int i = 0; i < 6; ++i) shapeMetadataWriter.writeFlag(false);
    for (int i = 0; i < 4; ++i) shapeMetadataWriter.writeFlag(false);
    for (int i = 0; i < 3; ++i) shapeMetadataWriter.writeFlag(false);
    shapeMetadataWriter.writeUnsigned(0, 32);
    shapeMetadataWriter.writeFlag(false);
    for (int i = 0; i < 8; ++i) shapeMetadataWriter.writeFlag(false);
    V12BitStream shapeMetadataStream(shapeMetadataWriter.data().data(),
                                     shapeMetadataWriter.data().size());
    V12::DecodedDataBlock shapeMetadata;
    assert(V12::readDataBlockPayload(shapeMetadataStream, 37, &shapeMetadata));
    assert(shapeMetadata.shapeFile == "shapes/native.dts");
    assert(!shapeMetadataStream.failed());

    V12BitWriter playerWriter;
    writeShapeBase(playerWriter); playerWriter.writeFlag(false);
    for (int i = 0; i < 13; ++i) playerWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 2; ++i) playerWriter.writeFlag(false);
    for (int i = 0; i < 9 + 1 + 8; ++i) playerWriter.writeUnsigned(0, 32);
    playerWriter.writeUnsigned(0, 7);
    for (int i = 0; i < 6 + 9 + 1; ++i) playerWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 32; ++i) playerWriter.writeFlag(false);
    for (int i = 0; i < 3; ++i) playerWriter.writeUnsigned(0, 32);
    playerWriter.writeFlag(false); playerWriter.writeUnsigned(0, 32); playerWriter.writeUnsigned(0, 32);
    playerWriter.writeFlag(false); playerWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 2; ++i) playerWriter.writeFlag(false);
    for (int i = 0; i < 3; ++i) playerWriter.writeFlag(false);
    for (int i = 0; i < 11; ++i) playerWriter.writeUnsigned(0, 32);
    playerWriter.writeUnsigned(0x15, 5);
    V12BitStream playerStream(playerWriter.data().data(), playerWriter.data().size());
    assert(V12::readDataBlockPayload(playerStream, 30));
    const uint32_t playerSentinel = playerStream.readUnsigned(5);
    assert(playerSentinel == 0x15 && !playerStream.failed());

    V12BitWriter projectileWriter;
    projectileWriter.writeHuffmanString("");
    projectileWriter.writeUnsigned(0, 32); projectileWriter.writeUnsigned(0, 32);
    projectileWriter.writeFlag(false); projectileWriter.writeFlag(false);
    projectileWriter.writeFlag(true); projectileWriter.writeUnsigned(17, 11);
    for (int i = 0; i < 14; ++i) projectileWriter.writeFlag(false);
    projectileWriter.writeFlag(false); projectileWriter.writeFlag(false);
    projectileWriter.writeUnsigned(0, 8); projectileWriter.writeUnsigned(0, 32);
    projectileWriter.writeUnsigned(0x12, 5);
    V12BitStream projectileStream(projectileWriter.data().data(), projectileWriter.data().size());
    assert(V12::readDataBlockPayload(projectileStream, 32));
    assert(projectileStream.readUnsigned(5) == 0x12 && !projectileStream.failed());

    V12::DnetHeader expected;
    expected.gameFlag = true;
    expected.connectSequenceBit = true;
    expected.sequence = 257;
    expected.highestAck = 128;
    expected.packetType = V12::PacketType::Data;
    expected.ackByteCount = 2;
    expected.ackMask = 0x1234;
    V12BitWriter writer;
    V12::writeDnetHeader(writer, expected);
    V12BitStream packet(writer.data().data(), writer.data().size());
    V12::DnetHeader actual;
    assert(V12::readDnetHeader(packet, actual));
    assert(actual.gameFlag == expected.gameFlag);
    assert(actual.connectSequenceBit == expected.connectSequenceBit);
    assert(actual.sequence == expected.sequence);
    assert(actual.highestAck == expected.highestAck);
    assert(actual.packetType == expected.packetType);
    assert(actual.ackByteCount == expected.ackByteCount);
    assert(actual.ackMask == expected.ackMask);
    V12::DnetHeader noGameFlag = expected;
    noGameFlag.gameFlag = false;
    V12BitWriter noGameFlagWriter;
    V12::writeDnetHeader(noGameFlagWriter, noGameFlag);
    V12BitStream noGameFlagStream(noGameFlagWriter.data().data(),
                                  noGameFlagWriter.data().size());
    V12::DnetHeader rejectedGameFlag;
    assert(!V12::readDnetHeader(noGameFlagStream, rejectedGameFlag));
    assert(std::abs(V12::decodeVehicleSteering(0.0f) + V12::DefaultMaxSteeringAngle) < 1e-6f);
    assert(std::abs(V12::decodeVehicleSteering(0.5f)) < 1e-6f);
    assert(std::abs(V12::decodeVehicleSteering(1.0f) - V12::DefaultMaxSteeringAngle) < 1e-6f);
    const auto lightning = shockLancePoints({0, 0, 0}, {2, 0, 0}, 0.5f);
    assert(lightning.size() >= 2 && lightning.size() <= 50);
    assert(lightning.front().x == 0.0f && lightning.back().x == 2.0f);
    const auto repeat = shockLancePoints({0, 0, 0}, {2, 0, 0}, 0.5f);
    assert(lightning.size() == repeat.size());
    for (size_t i = 0; i < lightning.size(); ++i) {
        assert(lightning[i].x == repeat[i].x);
        assert(lightning[i].y == repeat[i].y);
        assert(lightning[i].z == repeat[i].z);
    }

    V12::DnetHeader oversizedAck = expected;
    oversizedAck.ackByteCount = 5;
    V12BitWriter oversizedAckWriter;
    V12::writeDnetHeader(oversizedAckWriter, oversizedAck);
    V12BitStream oversizedAckStream(oversizedAckWriter.data().data(),
                                    oversizedAckWriter.data().size());
    V12::DnetHeader rejectedAck;
    assert(!V12::readDnetHeader(oversizedAckStream, rejectedAck));

    V12::RateInfo rateExpected;
    rateExpected.hasCurrent = true;
    rateExpected.updateDelay = 32;
    rateExpected.packetSize = 450;
    rateExpected.hasMaximum = true;
    rateExpected.maxUpdateDelay = 125;
    rateExpected.maxPacketSize = 1023; // 10-bit wire field maximum
    V12BitWriter rateWriter;
    V12::writeRateInfo(rateWriter, rateExpected);
    V12BitStream rateStream(rateWriter.data().data(), rateWriter.data().size());
    V12::RateInfo rateActual;
    assert(V12::readRateInfo(rateStream, rateActual));
    assert(rateActual.hasCurrent && rateActual.updateDelay == 32 && rateActual.packetSize == 450);
    assert(rateActual.hasMaximum && rateActual.maxUpdateDelay == 125 && rateActual.maxPacketSize == 1023);

    V12::ReceiveWindow window(false);
    assert(window.accept(10, false));
    assert(window.accept(11, false));
    assert(window.highestSequence() == 11);
    assert((window.acknowledgementMask() & 1u) != 0);
    assert(!window.accept(11, false));
    assert(window.accept(13, false));
    // Retail mRecvAckMask: bit n is packet (13 - n); 12 never arrived.
    assert(window.acknowledgementMask() == 0xdu);
    assert(!window.accept(12, true));
    V12::ReceiveWindow gapWindow(false);
    assert(gapWindow.accept(10, false));
    assert(gapWindow.accept(44, false));
    assert(gapWindow.acknowledgementMask() == 1);
    assert(gapWindow.accept(45, false));
    assert(gapWindow.acknowledgementMask() == 3);

    V12::ProtocolState protocol(2);
    protocol.noteSentDataPacket();
    V12::DnetHeader received;
    received.connectSequenceBit = false;
    received.sequence = 7;
    received.highestAck = 1;
    received.packetType = V12::PacketType::Data;
    received.ackByteCount = 1;
    received.ackMask = 1;
    auto protocolResult = protocol.processReceived(received);
    assert(protocolResult.accepted && protocolResult.dispatchData);
    assert(protocol.established());
    assert(protocolResult.acknowledgements.size() == 1 &&
           protocolResult.acknowledgements[0].sequence == 1 &&
           protocolResult.acknowledgements[0].acknowledged);
    assert(!protocol.processReceived(received).dispatchData);
    protocol.noteSentDataPacket();
    received.highestAck = 2;
    received.ackMask = 0;
    // Bit 0 is the highest acked packet itself (NetConnection::processRawPacket):
    // clear means the peer never got packet 2, so it is reported lost.
    auto lostResult = protocol.processReceived(received);
    assert(lostResult.accepted && lostResult.acknowledgements.size() == 1 &&
           lostResult.acknowledgements[0].sequence == 2 &&
           !lostResult.acknowledgements[0].acknowledged);
    V12::ProtocolState gapProtocol(2);
    for (int i = 0; i < 4; ++i) gapProtocol.noteSentDataPacket();
    V12::DnetHeader gapHeader = received;
    gapHeader.highestAck = 2;
    gapHeader.ackMask = 0x3;
    assert(gapProtocol.processReceived(gapHeader).acknowledgements.size() == 2);
    gapHeader.sequence = 8;
    gapHeader.highestAck = 4;
    gapHeader.ackMask = 0x2; // 3 arrived, 4 did not
    auto gapResult = gapProtocol.processReceived(gapHeader);
    assert(gapResult.accepted && gapResult.acknowledgements.size() == 2 &&
           gapResult.acknowledgements[0].sequence == 3 && gapResult.acknowledgements[0].acknowledged &&
           gapResult.acknowledgements[1].sequence == 4 && !gapResult.acknowledgements[1].acknowledged);
    {
        // FrozenGlory: moves at 248 and 283, missing server packets 247
        // and 249. Drop the first standalone ACK for 249 as well.
        V12::ProtocolState client, server;
        unsigned reports = 0, losses = 0;
        for (unsigned seq = 1; seq <= 283; ++seq) {
            const auto data = server.buildPacket(V12::PacketType::Data);
            if (seq == 247 || seq == 249) continue;
            V12BitStream payload(data.data(), data.size());
            V12::DnetHeader incoming;
            assert(V12::readDnetHeader(payload, incoming));
            auto result = client.processReceived(incoming);
            assert(result.dispatchData);
            if (seq == 248 || seq == 250) assert(result.ackDue);
            if (seq == 258) {
                V12::ProtocolState restored;
                restored.restore(client.snapshot());
                assert(restored.snapshot().lastAckSent == 250);
            }
            const bool normalSend = seq <= 246 || seq == 248 || seq == 283;
            if (!normalSend && !result.ackDue) continue;
            const auto ack = client.buildPacket(normalSend ? V12::PacketType::Data : V12::PacketType::Ack);
            V12BitStream stream(ack.data(), ack.size());
            V12::DnetHeader h;
            assert(V12::readDnetHeader(stream, h) && h.highestAck == seq);
            if (!normalSend) {
                assert(h.sequence == 247);
                ++reports;
                if (seq == 250) continue;
            }
            const auto feedback = server.processReceived(h);
            assert(feedback.accepted && !feedback.ackDue);
            for (const auto& note : feedback.acknowledgements) {
                const bool missing = note.sequence == 247 || note.sequence == 249;
                assert(note.acknowledged == !missing);
                if (missing) {
                    assert(seq <= 258);
                    ++losses;
                }
            }
        }
        assert(losses == 2 && reports == 5 && server.highestAcknowledged() == 283);

        // Beyond the 32-bit window a newer packet's bit must not be reused.
        V12::ProtocolState delayed;
        for (int i = 0; i < 35; ++i) delayed.noteSentDataPacket();
        V12::DnetHeader ack{};
        ack.packetType = V12::PacketType::Ack;
        ack.highestAck = 35;
        ack.ackByteCount = 4;
        ack.ackMask = 0xffffffffu;
        const auto result = delayed.processReceived(ack);
        assert(result.acknowledgements.size() == 35);
        for (const auto& note : result.acknowledgements)
            assert(note.acknowledged == (note.sequence > 3));
    }
    V12::ProtocolState ordering(0);
    V12::DnetHeader ordered = received;
    ordered.highestAck = 0;
    ordered.ackMask = 0;
    ordered.sequence = 1;
    assert(ordering.processReceived(ordered).dispatchData);
    ordered.sequence = 3;
    assert(ordering.processReceived(ordered).dispatchData);
    // Packet 2 was lost: the mask acks 3 (bit 0) and 1 (bit 2), never 2.
    assert(ordering.snapshot().receiveAckMask == 0x5u);
    ordered.sequence = 2;
    // A packet older than the last one received wraps out of the window and
    // is refused whole, so it is not acknowledged either.
    const auto lateResult = ordering.processReceived(ordered);
    assert(!lateResult.accepted && !lateResult.dispatchData);
    assert(ordering.snapshot().receiveAckMask == 0x5u);
    // An ack-only packet moves the window without marking itself received.
    ordered.sequence = 4;
    ordered.packetType = V12::PacketType::Ack;
    assert(!ordering.processReceived(ordered).dispatchData);
    assert(ordering.snapshot().receiveAckMask == 0xau);
    ordered.packetType = V12::PacketType::Data;
    auto nativePing = protocol.buildPacket(V12::PacketType::Ping);
    V12BitStream nativePingStream(nativePing.data(), nativePing.size());
    V12::DnetHeader nativePingHeader;
    assert(V12::readDnetHeader(nativePingStream, nativePingHeader));
    assert(nativePingHeader.gameFlag);
    assert(nativePingHeader.packetType == V12::PacketType::Ping);
    assert(nativePingHeader.sequence == 2);
    assert(nativePingHeader.highestAck == 7);
    V12::ClientPacketOptions clientOptions;
    clientOptions.moveStart = 12;
    clientOptions.advertiseMaxRate = true;
    clientOptions.maxUpdateDelay = 32;
    clientOptions.maxPacketSize = 450;
    V12::ClientMove move;
    move.x = 1.0f;
    move.yaw = 0.25f;
    move.trigger[0] = true;
    clientOptions.moves.push_back(move);
    clientOptions.events.push_back({17, 9, [](V12BitWriter& event) {
        event.writeUnsigned(0x1234, 16);
    }});
    auto clientPacket = protocol.buildClientPacket(clientOptions);
    V12BitStream clientStream(clientPacket.data(), clientPacket.size());
    V12::DnetHeader clientHeader;
    assert(V12::readDnetHeader(clientStream, clientHeader));
    assert(clientHeader.packetType == V12::PacketType::Data);
    assert(clientHeader.sequence == 3);
    assert(clientStream.readFlag() == false); // current rate
    assert(clientStream.readFlag());
    assert(clientStream.readUnsigned(10) == 32);
    assert(clientStream.readUnsigned(10) == 450);
    assert(!clientStream.readFlag()); // first person
    assert(clientStream.readUnsigned(32) == 0);
    assert(clientStream.readUnsigned(32) == 12);
    assert(clientStream.readUnsigned(5) == 1);
    assert(clientStream.readFlag()); // yaw present
    assert(clientStream.readUnsigned(16) != 0);
    assert(!clientStream.readFlag()); // pitch absent
    assert(!clientStream.readFlag()); // roll absent
    assert(clientStream.readUnsigned(6) == 32);
    assert(clientStream.readUnsigned(6) == 16);
    assert(clientStream.readUnsigned(6) == 16);
    assert(!clientStream.readFlag()); // free look
    assert(clientStream.readFlag());
    for (int i = 1; i < 6; ++i) assert(!clientStream.readFlag());
    assert(!clientStream.readFlag()); // FOV unchanged
    assert(!clientStream.readFlag()); // no unguaranteed events
    assert(clientStream.readFlag()); // guaranteed event
    assert(!clientStream.readFlag()); // explicit sequence
    assert(clientStream.readUnsigned(7) == 17);
    assert(clientStream.readUnsigned(6) == 9);
    assert(clientStream.readUnsigned(16) == 0x1234);
    assert(!clientStream.readFlag()); // end guaranteed events
    assert(!clientStream.failed());
    V12::ClientPacketOptions oversizedOptions;
    for (int i = 0; i < 4; ++i) {
        oversizedOptions.events.push_back({(uint8_t)i, 9, [](V12BitWriter& event) {
            event.writeUnsigned(0, 3000);
        }});
    }
    const auto boundedPacket = protocol.buildClientPacket(oversizedOptions);
    assert(boundedPacket.size() <= 450);
    V12BitWriter serverPrefixWriter;
    V12::writeRateInfo(serverPrefixWriter, {});
    serverPrefixWriter.writeUnsigned(42, 32); // last move ack
    serverPrefixWriter.writeFlag(false); // damage/whiteout
    serverPrefixWriter.writeFlag(false); // self lock state
    serverPrefixWriter.writeFlag(false); // seeker state
    serverPrefixWriter.writeFlag(false); // pinged
    serverPrefixWriter.writeFlag(false); // jammed
    serverPrefixWriter.writeFlag(false); // control object
    serverPrefixWriter.writeFlag(false); // target visibility terminator
    serverPrefixWriter.writeFlag(false); // camera FOV
    serverPrefixWriter.writeFlag(false); // no unguaranteed events
    serverPrefixWriter.writeFlag(false); // no guaranteed events
    V12BitStream serverPrefixStream(serverPrefixWriter.data().data(),
                                    serverPrefixWriter.data().size());
    V12::ServerGameState serverState;
    V12::NetStringTable prefixStrings;
    std::vector<V12::ServerEvent> noServerEvents;
    size_t serverEventsEnd = 0;
    assert(V12::readServerPacketEvents(serverPrefixStream, prefixStrings,
                                       noServerEvents, &serverState, nullptr,
                                       &serverEventsEnd));
    assert(noServerEvents.empty() && serverState.lastMoveAck == 42);
    assert(serverEventsEnd == serverPrefixStream.position());
    V12::ProtocolState serverProtocol(5);
    V12::ServerPacketOptions serverPacketOptions;
    serverPacketOptions.ghosts.push_back({3, 25, true, false,
        [](V12BitWriter& writer) {
            writer.writeFlag(false); writer.writeFlag(false); writer.writeFlag(false);
            writer.writeFlag(false); writer.writeFlag(false); writer.writeFlag(false);
            writer.writeFlag(false); writer.writeFlag(false);
            writer.writeUnsigned(31, 5);
        }});
    const auto serverPacket = serverProtocol.buildServerPacket(serverPacketOptions);
    V12BitStream serverPacketStream(serverPacket.data(), serverPacket.size());
    V12::DnetHeader serverPacketHeader;
    assert(V12::readDnetHeader(serverPacketStream, serverPacketHeader));
    std::vector<V12::ServerEvent> serverPacketEvents;
    size_t serverPacketEventsEnd = 0;
    assert(V12::readServerPacketEvents(serverPacketStream, prefixStrings,
                                       serverPacketEvents, nullptr, nullptr,
                                       &serverPacketEventsEnd));
    V12BitStream serverGhostStream(serverPacket.data(), serverPacket.size(),
                                   serverPacketEventsEnd);
    V12::GhostTracker serverPacketGhosts;
    std::vector<V12::GhostUpdate> serverPacketUpdates;
    assert(V12::readGhostUpdates(serverGhostStream, serverPacketGhosts,
        serverPacketUpdates, [](V12BitStream& ghost, uint16_t, uint16_t classId, bool initial) {
            return classId == 25 && V12::readPlayerGhostPayload(ghost, initial, {}, nullptr);
        }));
    assert(serverPacketUpdates.size() == 1 &&
           serverPacketUpdates[0].operation == V12::GhostUpdate::Operation::Create);
    V12::ServerPacketOptions serverUpdateOptions;
    serverUpdateOptions.ghosts.push_back({3, 25, false, false,
        [](V12BitWriter& writer) {
            writer.writeFlag(false); writer.writeFlag(false); writer.writeFlag(false);
            writer.writeFlag(false); writer.writeFlag(false); writer.writeFlag(false);
            writer.writeFlag(false); writer.writeFlag(false);
            writer.writeUnsigned(31, 5);
        }});
    const auto serverUpdatePacket = serverProtocol.buildServerPacket(serverUpdateOptions);
    V12BitStream serverUpdateStream(serverUpdatePacket.data(), serverUpdatePacket.size());
    V12::DnetHeader serverUpdateHeader;
    assert(V12::readDnetHeader(serverUpdateStream, serverUpdateHeader));
    size_t serverUpdateEventsEnd = 0;
    std::vector<V12::ServerEvent> serverUpdateEvents;
    assert(V12::readServerPacketEvents(serverUpdateStream, prefixStrings,
                                       serverUpdateEvents, nullptr, nullptr,
                                       &serverUpdateEventsEnd));
    V12BitStream serverGhostUpdateStream(serverUpdatePacket.data(),
                                         serverUpdatePacket.size(),
                                         serverUpdateEventsEnd);
    serverPacketUpdates.clear();
    assert(V12::readGhostUpdates(serverGhostUpdateStream, serverPacketGhosts,
        serverPacketUpdates, [](V12BitStream& ghost, uint16_t, uint16_t classId, bool initial) {
            return classId == 25 && V12::readPlayerGhostPayload(ghost, initial, {}, nullptr);
        }));
    assert(serverUpdateOptions.emittedGhosts.size() == 1 &&
           serverPacketUpdates.size() == 1 &&
           serverPacketUpdates[0].operation == V12::GhostUpdate::Operation::Update);
    V12::ServerPacketOptions serverDeleteOptions;
    serverDeleteOptions.ghosts.push_back({3, 0, false, true, {}});
    const auto serverDeletePacket = serverProtocol.buildServerPacket(serverDeleteOptions);
    V12BitStream serverDeleteStream(serverDeletePacket.data(), serverDeletePacket.size());
    V12::DnetHeader serverDeleteHeader;
    assert(V12::readDnetHeader(serverDeleteStream, serverDeleteHeader));
    size_t serverDeleteEventsEnd = 0;
    std::vector<V12::ServerEvent> serverDeleteEvents;
    assert(V12::readServerPacketEvents(serverDeleteStream, prefixStrings,
                                       serverDeleteEvents, nullptr, nullptr,
                                       &serverDeleteEventsEnd));
    V12BitStream serverGhostDeleteStream(serverDeletePacket.data(),
                                         serverDeletePacket.size(),
                                         serverDeleteEventsEnd);
    serverPacketUpdates.clear();
    assert(V12::readGhostUpdates(serverGhostDeleteStream, serverPacketGhosts,
        serverPacketUpdates, [](V12BitStream&, uint16_t, uint16_t, bool) {
            return true;
        }));
    assert(serverDeleteOptions.emittedGhosts.size() == 1 &&
           serverPacketUpdates.size() == 1 &&
           serverPacketUpdates[0].operation == V12::GhostUpdate::Operation::Delete &&
           serverPacketGhosts.get(3) == nullptr);

    // An unsupported class has no self-describing payload boundary. The
    // decoder must stop immediately after the class id rather than consuming
    // a guessed base-class layout.
    V12BitWriter unknownGhostWriter;
    unknownGhostWriter.writeFlag(true);       // ghost section present
    unknownGhostWriter.writeUnsigned(4, 3);   // 7-bit ghost indices
    unknownGhostWriter.writeFlag(true);       // one update
    unknownGhostWriter.writeUnsigned(7, 7);   // index
    unknownGhostWriter.writeFlag(false);      // not deleted
    unknownGhostWriter.writeUnsigned(127, 7); // unsupported class
    unknownGhostWriter.writeUnsigned(0x3ff, 10); // must remain unread
    V12BitStream unknownGhostStream(unknownGhostWriter.data().data(),
                                    unknownGhostWriter.data().size());
    V12::GhostTracker unknownGhosts;
    std::vector<V12::GhostUpdate> unknownUpdates;
    assert(!V12::readGhostUpdates(unknownGhostStream, unknownGhosts,
        unknownUpdates, [](V12BitStream&, uint16_t, uint16_t, bool) {
            return false;
        }));
    assert(unknownUpdates.size() == 1 && unknownUpdates[0].failed);
    assert(unknownGhostStream.position() == 20);
    assert(unknownGhosts.size() == 0);

    V12BitWriter truncatedGhostWriter;
    truncatedGhostWriter.writeFlag(true);
    truncatedGhostWriter.writeUnsigned(4, 3);
    truncatedGhostWriter.writeFlag(true);
    V12BitStream truncatedGhostStream(truncatedGhostWriter.data().data(),
                                      truncatedGhostWriter.data().size());
    std::vector<V12::GhostUpdate> truncatedUpdates;
    assert(!V12::readGhostUpdates(truncatedGhostStream, unknownGhosts,
        truncatedUpdates));
    assert(truncatedGhostStream.failed());

    // The stock server gets both the command and its HUD name as registered
    // connection tags, not process-local Torque IDs or ordinary strings.
    V12::NetStringTable scoreStrings;
    auto scoreEvents = V12::buildRemoteCommandEvents(
        scoreStrings, "ShowHud", {"scoreScreen"}, true);
    assert(scoreEvents.size() == 3 && scoreEvents[0].classId == 7 &&
           scoreEvents[1].classId == 7 && scoreEvents[2].classId == 9);
    V12BitWriter scorePayload;
    scoreEvents.back().write(scorePayload);
    V12BitStream scoreReader(scorePayload.data().data(), scorePayload.data().size());
    assert(scoreReader.readUnsigned(5) == 2);
    assert(scoreReader.readUnsigned(2) == 2);
    const auto* scoreCommand = scoreStrings.get((uint16_t)scoreReader.readUnsigned(10));
    assert(scoreCommand && *scoreCommand == "ShowHud");
    assert(scoreReader.readUnsigned(2) == 2);
    const auto* scoreHud = scoreStrings.get((uint16_t)scoreReader.readUnsigned(10));
    assert(scoreHud && *scoreHud == "scoreScreen");
    assert(V12::buildRemoteCommandEvents(scoreStrings, "HideHud", {"scoreScreen"}, true).size() == 2);
    assert(V12::buildRemoteCommandEvents(scoreStrings, "ShowHud", {"scoreScreen"}, true).size() == 1);

    const double recordedClock = HudClock::anchor(4.0, 22.3645);
    assert(HudClock::displaySeconds(17.0, recordedClock) == 22 * 60 + 8);
    assert(HudClock::displaySeconds(17.0, 0) == 17); // stock unseeded clock
    assert(HudClock::displaySeconds(17.0, HudClock::anchor(15.0, 0)) == 2);
    assert(HudClock::displaySeconds(17.0, HudClock::anchor(15.0, -1)) == 62);
    assert(HudClock::displaySeconds(17.0, HudClock::anchor(15.0, 0.025)) == 0);
    assert(HudClock::displaySeconds(19.0, HudClock::anchor(15.0, 0.025)) == 2);

    const float cube[4][4] = {{1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1}};
    const TerrainClip::Frustum frustum(cube);
    assert(frustum.outside({2,0,0}, {3,1,1}));
    assert(frustum.outside({-3,0,0}, {-2,1,1}));
    assert(frustum.outside({0,0,-3}, {1,1,-2}));
    assert(frustum.outside({0,0,2}, {1,1,3}));
    assert(!frustum.outside({1,0,0}, {3,1,1})); // touching a plane is kept
    assert(!frustum.outside({-2,-2,-2}, {2,2,2})); // surrounds the view

    const double fog = TerrainClip::fogCullRadiusSquared(true, 400, 500);
    assert(TerrainClip::outsideFog({0,0,0}, {510,0,0}, {600,20,20}, fog));
    assert(TerrainClip::outsideFog({0,0,0}, {0,510,0}, {20,600,20}, fog)); // full 3D
    assert(!TerrainClip::outsideFog({0,0,0}, {499,0,0}, {600,20,20}, fog)); // straddles
    assert(!TerrainClip::outsideFog({0,0,0}, {500,0,0}, {600,20,20}, fog)); // boundary margin
    assert(!TerrainClip::outsideFog({0,0,0}, {510,0,0}, {600,20,20},
                                    TerrainClip::fogCullRadiusSquared(false, 400, 500)));
    assert(TerrainClip::fogCullRadiusSquared(true, 500, 500) == 0);
    assert(TerrainClip::fogCullRadiusSquared(true, -1, 500) == 0);

    V12::NetStringTable commandStrings;
    auto commandEvents = V12::buildRemoteCommandEvents(
        commandStrings, "setPlayerTeam", {"0"});
    assert(commandEvents.size() == 2);
    assert(commandEvents[0].classId == 7);
    V12BitWriter netStringPayload;
    commandEvents[0].write(netStringPayload);
    V12BitStream netStringPayloadStream(netStringPayload.data().data(),
                                         netStringPayload.data().size());
    assert(netStringPayloadStream.readUnsigned(10) == 1);
    assert(netStringPayloadStream.readFlag());
    assert(!netStringPayloadStream.readFlag());
    assert(netStringPayloadStream.readHuffmanString() == "setPlayerTeam");
    V12BitWriter commandPayload;
    commandEvents[1].write(commandPayload);
    V12BitStream commandPayloadStream(commandPayload.data().data(),
                                      commandPayload.data().size());
    assert(commandPayloadStream.readUnsigned(5) == 2);
    assert(commandPayloadStream.readUnsigned(2) == 2);
    assert(commandPayloadStream.readUnsigned(10) == 1);
    assert(commandPayloadStream.readUnsigned(2) == 3);
    assert(!commandPayloadStream.readFlag());
    assert(commandPayloadStream.readFlag());
    assert(commandPayloadStream.readUnsigned(7) == 0);
    assert(!commandPayloadStream.failed());
    auto repeatedCommand = V12::buildRemoteCommandEvents(
        commandStrings, "setPlayerTeam", {"1"});
    assert(repeatedCommand.size() == 1);
    V12::NetStringTable serverStrings;
    V12BitWriter serverEventsWriter;
    serverEventsWriter.writeFlag(false); // no unguaranteed events
    serverEventsWriter.writeFlag(true);  // guaranteed list continues
    V12::EventHeader netEvent{true, false, 7, 1};
    V12::writeEventHeader(serverEventsWriter, true, netEvent);
    serverEventsWriter.writeUnsigned(1, 10);
    serverEventsWriter.writeFlag(true);
    serverEventsWriter.writeHuffmanString("setPlayerTeam");
    serverEventsWriter.writeFlag(true); // another guaranteed event
    V12::EventHeader remoteEvent{true, false, 9, 2};
    V12::writeEventHeader(serverEventsWriter, true, remoteEvent);
    commandEvents[1].write(serverEventsWriter);
    serverEventsWriter.writeFlag(false); // end guaranteed list
    V12BitStream serverEventsStream(serverEventsWriter.data().data(),
                                    serverEventsWriter.data().size());
    std::vector<V12::ServerEvent> decodedEvents;
    assert(V12::readServerEvents(serverEventsStream, serverStrings, decodedEvents));
    assert(decodedEvents.size() == 2);
    assert(decodedEvents[0].classId == 7);
    assert(decodedEvents[1].classId == 9);
    assert(serverStrings.get(1) && *serverStrings.get(1) == "setPlayerTeam");
    assert(decodedEvents[1].message == "setPlayerTeam 0");
    V12BitWriter clearNetStringWriter;
    clearNetStringWriter.writeFlag(false);
    clearNetStringWriter.writeFlag(true);
    V12::writeEventHeader(clearNetStringWriter, true, netEvent);
    clearNetStringWriter.writeUnsigned(1, 10);
    clearNetStringWriter.writeFlag(false); // slot is cleared/released
    clearNetStringWriter.writeFlag(false);
    V12BitStream clearNetStringStream(clearNetStringWriter.data().data(),
                                      clearNetStringWriter.data().size());
    std::vector<V12::ServerEvent> clearedStringEvents;
    assert(V12::readServerEvents(clearNetStringStream, serverStrings,
                                 clearedStringEvents));
    assert(!serverStrings.get(1));
    for (unsigned batchIndex : {0u, 1u}) {
        V12BitWriter unbatched;
        unbatched.writeFlag(false);
        unbatched.writeFlag(true);
        V12::writeEventHeader(unbatched, true, V12::EventHeader{true, false, 19, 1});
        unbatched.writeFlag(true);
        unbatched.writeUnsigned(848, 11);
        unbatched.writeUnsigned(37, 7); // ShapeBaseData
        unbatched.writeUnsigned(batchIndex, 11);
        unbatched.writeUnsigned(0, 12);
        unbatched.writeBits(shapeMetadataWriter.data().data(), shapeMetadataWriter.sizeBits());
        unbatched.writeFlag(false);
        V12BitStream reader(unbatched.data().data(), unbatched.data().size());
        std::vector<V12::ServerEvent> events;
        V12::NetStringTable tags;
        const bool ok = V12::readServerEvents(reader, tags, events);
        assert(ok == (batchIndex == 0));
        if (ok)
            assert(events.size() == 1 && events[0].hasDatablock && events[0].datablockObject == 848 &&
                   events[0].datablockData.shapeFile == "shapes/native.dts");
    }
    V12BitWriter mixedEventsWriter;
    mixedEventsWriter.writeFlag(false);
    mixedEventsWriter.writeFlag(true);
    V12::EventHeader datablockEvent{true, false, 19, 1};
    V12::writeEventHeader(mixedEventsWriter, true, datablockEvent);
    mixedEventsWriter.writeFlag(false); // SimDataBlockEvent mProcess
    mixedEventsWriter.writeFlag(true);
    V12::EventHeader mixedNetEvent{true, false, 7, 2};
    V12::writeEventHeader(mixedEventsWriter, true, mixedNetEvent);
    mixedEventsWriter.writeUnsigned(1, 10);
    mixedEventsWriter.writeFlag(true);
    mixedEventsWriter.writeHuffmanString("setPlayerTeam");
    mixedEventsWriter.writeFlag(true);
    V12::EventHeader mixedRemoteEvent{true, false, 9, 3};
    V12::writeEventHeader(mixedEventsWriter, true, mixedRemoteEvent);
    commandEvents[1].write(mixedEventsWriter);
    mixedEventsWriter.writeFlag(false);
    V12BitStream mixedEventsStream(mixedEventsWriter.data().data(),
                                   mixedEventsWriter.data().size());
    V12::NetStringTable mixedStrings;
    std::vector<V12::ServerEvent> mixedEvents;
    assert(V12::readServerEvents(mixedEventsStream, mixedStrings, mixedEvents));
    assert(mixedEvents.size() == 3 && mixedEvents[0].classId == 19 &&
           mixedEvents[2].message == "setPlayerTeam 0");
    assert(!mixedEvents[0].datablockProcess && !mixedEvents[0].hasDatablock);
    V12BitWriter processedDbWriter;
    processedDbWriter.writeFlag(false);
    processedDbWriter.writeFlag(true);
    V12::EventHeader processedDbHeader{true, false, 19, 1};
    V12::writeEventHeader(processedDbWriter, true, processedDbHeader);
    processedDbWriter.writeFlag(true); // mProcess
    processedDbWriter.writeUnsigned(4, 11);
    processedDbWriter.writeUnsigned(18, 7); // GameBaseData
    processedDbWriter.writeUnsigned(0, 11);
    processedDbWriter.writeUnsigned(1, 12);
    processedDbWriter.writeFlag(true);
    V12::EventHeader processedRemoteHeader{true, false, 9, 2};
    V12::writeEventHeader(processedDbWriter, true, processedRemoteHeader);
    commandEvents[1].write(processedDbWriter);
    processedDbWriter.writeFlag(false);
    V12BitStream processedDbStream(processedDbWriter.data().data(),
                                   processedDbWriter.data().size());
    V12::NetStringTable processedDbStrings;
    processedDbStrings.set(1, "setPlayerTeam");
    std::vector<V12::ServerEvent> processedDbEvents;
    assert(V12::readServerEvents(processedDbStream, processedDbStrings,
                                 processedDbEvents));
    assert(processedDbEvents.size() == 2 && processedDbEvents[0].hasDatablock &&
           processedDbEvents[0].datablockClassName == "GameBaseData" &&
           processedDbEvents[1].message == "setPlayerTeam 0");
    V12BitWriter truncatedDbWriter;
    truncatedDbWriter.writeFlag(false);
    truncatedDbWriter.writeFlag(true);
    V12::EventHeader truncatedDbHeader{true, false, 19, 1};
    V12::writeEventHeader(truncatedDbWriter, true, truncatedDbHeader);
    truncatedDbWriter.writeFlag(true); // mProcess
    truncatedDbWriter.writeUnsigned(4, 11); // object
    truncatedDbWriter.writeUnsigned(37, 7); // ShapeBaseData, payload deliberately absent
    truncatedDbWriter.writeUnsigned(0, 11); // index
    truncatedDbWriter.writeUnsigned(0, 12); // standalone definition
    V12BitStream truncatedDbStream(truncatedDbWriter.data().data(),
                                   truncatedDbWriter.data().size());
    V12::NetStringTable truncatedDbStrings;
    std::vector<V12::ServerEvent> truncatedDbEvents;
    assert(!V12::readServerEvents(truncatedDbStream, truncatedDbStrings,
                                  truncatedDbEvents));
    V12BitWriter ghostingEventWriter;
    ghostingEventWriter.writeFlag(false);
    ghostingEventWriter.writeFlag(true);
    V12::EventHeader ghostingHeader{true, false, 4, 8};
    V12::writeEventHeader(ghostingEventWriter, true, ghostingHeader);
    auto ghostingEvent = V12::makeGhostingMessageEvent(0x12345678, 0, 321);
    ghostingEvent.write(ghostingEventWriter);
    ghostingEventWriter.writeFlag(false);
    V12BitStream ghostingEventStream(ghostingEventWriter.data().data(),
                                     ghostingEventWriter.data().size());
    std::vector<V12::ServerEvent> ghostingEvents;
    assert(V12::readServerEvents(ghostingEventStream, mixedStrings, ghostingEvents));
    assert(ghostingEvents.size() == 1 && ghostingEvents[0].hasGhostingMessage);
    assert(ghostingEvents[0].ghostSequence == 0x12345678 &&
           ghostingEvents[0].ghostMessage == 0 && ghostingEvents[0].ghostCount == 321);
    V12BitWriter alwaysEventWriter;
    alwaysEventWriter.writeFlag(false);
    alwaysEventWriter.writeFlag(true);
    V12::EventHeader alwaysHeader{true, false, 3, 4};
    V12::writeEventHeader(alwaysEventWriter, true, alwaysHeader);
    alwaysEventWriter.writeUnsigned(77, 10);
    alwaysEventWriter.writeFlag(false);
    alwaysEventWriter.writeFlag(false);
    V12BitStream alwaysEventStream(alwaysEventWriter.data().data(),
                                   alwaysEventWriter.data().size());
    std::vector<V12::ServerEvent> alwaysEvents;
    assert(V12::readServerEvents(alwaysEventStream, mixedStrings, alwaysEvents));
    assert(alwaysEvents.size() == 1 && alwaysEvents[0].hasGhostAlways &&
           alwaysEvents[0].ghostAlwaysIndex == 77 &&
           !alwaysEvents[0].ghostAlwaysHasData);

    // A scoped-always ghost's full update is inline: its decoder must
    // leave the following reliable GhostAlwaysDone event at the right bit.
    V12BitWriter embedded;
    embedded.writeFlag(false); // no unguaranteed events
    embedded.writeFlag(true);
    V12::writeEventHeader(embedded, true, alwaysHeader);
    embedded.writeUnsigned(17, 10);
    embedded.writeFlag(true);
    embedded.writeUnsigned(20, 7); // Marker
    embedded.writeUnsigned(0x41300000, 32); // 11.0f
    embedded.writeUnsigned(0x41b00000, 32);
    embedded.writeUnsigned(0x42040000, 32);
    embedded.writeFlag(true);
    V12::writeEventHeader(embedded, true, ghostingHeader, true);
    ghostingEvent.write(embedded);
    embedded.writeFlag(false);
    V12BitStream embeddedStream(embedded.data().data(), embedded.data().size());
    std::vector<V12::ServerEvent> embeddedEvents;
    assert(V12::readServerEvents(embeddedStream, mixedStrings, embeddedEvents));
    assert(embeddedEvents.size() == 2 && embeddedEvents[0].ghostAlwaysState &&
           embeddedEvents[0].ghostAlwaysIndex == 17 &&
           embeddedEvents[0].ghostAlwaysClass == 20 &&
           embeddedEvents[1].hasGhostingMessage && embeddedEvents[1].ghostMessage == 0);

    V12BitWriter cameraPacket;
    cameraPacket.writeFlag(false); // current rate unchanged
    cameraPacket.writeFlag(false); // maximum rate unchanged
    cameraPacket.writeUnsigned(23, 32); // move acknowledgement
    for (int i = 0; i < 5; ++i) cameraPacket.writeFlag(false); // damage, lock, seeker, ping, jam
    cameraPacket.writeFlag(true); // control object present
    cameraPacket.writeFlag(true); // full Camera packet data
    cameraPacket.writeUnsigned(17, 10);
    cameraPacket.writeUnsigned(0, 32); // energy
    cameraPacket.writeUnsigned(0, 32); // recharge
    cameraPacket.writeUnsigned(0x41300000, 32); // x = 11
    cameraPacket.writeUnsigned(0x41b00000, 32); // y = 22
    cameraPacket.writeUnsigned(0x42040000, 32); // z = 33
    cameraPacket.writeUnsigned(0x3e800000, 32); // pitch = .25
    cameraPacket.writeUnsigned(0x3f000000, 32); // yaw = .5
    cameraPacket.writeUnsigned(2, 3); // Fly camera (no orbit fields)
    cameraPacket.writeFlag(false); // no visibility words
    cameraPacket.writeFlag(false); // FOV unchanged
    cameraPacket.writeFlag(false); // no unguaranteed events
    cameraPacket.writeFlag(true);
    V12::writeEventHeader(cameraPacket, true, ghostingHeader);
    ghostingEvent.write(cameraPacket);
    cameraPacket.writeFlag(false); // end reliable events
    V12::GhostTracker cameraGhosts;
    assert(cameraGhosts.create(17, 4));
    V12BitStream cameraStream(cameraPacket.data().data(), cameraPacket.data().size());
    V12::ServerGameState cameraState;
    V12Vec3 cameraOrigin;
    std::vector<V12::ServerEvent> followingEvents;
    assert(V12::readServerPacketEvents(cameraStream, mixedStrings, followingEvents,
                                      &cameraState, &cameraOrigin, nullptr, &cameraGhosts));
    assert(cameraState.controlGhost == 17 && cameraState.hasCameraTransform &&
           cameraState.cameraPitch == 0.25f && cameraState.cameraYaw == 0.5f &&
           cameraState.lastMoveAck == 23 && cameraOrigin.z == 33.0f &&
           followingEvents.size() == 1 && followingEvents[0].hasGhostingMessage);
    assert(!cameraState.cameraOrbit);
    V12BitWriter orbitPacket;
    orbitPacket.writeUnsigned(0, 2); // rates
    orbitPacket.writeUnsigned(23, 32);
    orbitPacket.writeUnsigned(0, 5);
    orbitPacket.writeFlag(true);
    orbitPacket.writeFlag(true);
    orbitPacket.writeUnsigned(17, 10);
    for (unsigned i = 0; i < 7; ++i) orbitPacket.writeUnsigned(0, 32); // energy, anchor and angles
    orbitPacket.writeUnsigned(3, 3);
    orbitPacket.writeUnsigned(0x3f800000, 32); // min=1
    orbitPacket.writeUnsigned(0x41200000, 32); // max=10
    orbitPacket.writeUnsigned(0x41200000, 32); // current=10, not universally the rendered offset
    orbitPacket.writeFlag(false);
    orbitPacket.writeUnsigned(0, 10); // valid ghost zero
    orbitPacket.writeUnsigned(0, 4); // visibility, FOV, both event lists
    V12BitStream orbitStream(orbitPacket.data().data(), orbitPacket.data().size());
    std::vector<V12::ServerEvent> emptyOrbitEvents;
    assert(V12::readServerPacketEvents(orbitStream, mixedStrings, emptyOrbitEvents,
                                      &cameraState, &cameraOrigin, nullptr, &cameraGhosts));
    assert(cameraState.hasCameraTransform && cameraState.cameraOrbit &&
           cameraState.cameraOrbit->target == 0 && !cameraState.cameraOrbit->observeThrough &&
           cameraState.cameraOrbit->minimum == 1 && cameraState.cameraOrbit->maximum == 10 &&
           cameraState.cameraOrbit->current == 10 && emptyOrbitEvents.empty());
    V12BitStream leaveOrbitStream(cameraPacket.data().data(), cameraPacket.data().size());
    std::vector<V12::ServerEvent> leaveOrbitEvents;
    assert(V12::readServerPacketEvents(leaveOrbitStream, mixedStrings, leaveOrbitEvents,
                                      &cameraState, &cameraOrigin, nullptr, &cameraGhosts));
    assert(cameraState.hasCameraTransform && !cameraState.cameraOrbit);
    V12BitStream unknownControlStream(cameraPacket.data().data(), cameraPacket.data().size());
    std::vector<V12::ServerEvent> unknownControlEvents;
    assert(!V12::readServerPacketEvents(unknownControlStream, mixedStrings, unknownControlEvents));

    // A real retail ShapeBase layout: sound precedes compact script threads,
    // and a mounted image has one skin field, five state bits and three fire bits.
    V12BitWriter retailPlayer;
    retailPlayer.writeFlag(false); // datablock unchanged
    retailPlayer.writeFlag(false); // target unchanged
    retailPlayer.writeFlag(true); // ShapeBase submasks
    retailPlayer.writeFlag(false); // damage unchanged
    retailPlayer.writeFlag(true); // sounds changed
    retailPlayer.writeFlag(true); retailPlayer.writeFlag(true); retailPlayer.writeUnsigned(42, 11);
    retailPlayer.writeUnsigned(0, 3); // other sound slots
    retailPlayer.writeFlag(true); // threads changed
    retailPlayer.writeFlag(true); retailPlayer.writeUnsigned(17, 5); retailPlayer.writeUnsigned(0, 2);
    retailPlayer.writeFlag(false); retailPlayer.writeFlag(true); // reverse and at end
    retailPlayer.writeUnsigned(0, 3); // other threads
    retailPlayer.writeFlag(true); // images changed
    retailPlayer.writeFlag(true); retailPlayer.writeFlag(true); retailPlayer.writeUnsigned(121, 11);
    retailPlayer.writeFlag(false); // no skin
    retailPlayer.writeUnsigned(6, 5); // loaded and ammo
    retailPlayer.writeUnsigned(1, 3); // fire count
    retailPlayer.writeFlag(false); // initial force fire
    retailPlayer.writeUnsigned(0, 7); // other images
    retailPlayer.writeUnsigned(0, 2); // cloak, mount
    retailPlayer.writeUnsigned(0, 4); // impact, action, arm, not controlled
    retailPlayer.writeFlag(true); // movement
    retailPlayer.writeUnsigned(1, 3); retailPlayer.writeUnsigned(0, 3); // no recovery, falling, jetting
    retailPlayer.writeUnsigned(3, 2); // absolute xyz follows
    retailPlayer.writeUnsigned(0x41200000, 32); // x = 10
    retailPlayer.writeUnsigned(0x40000000, 32); // y = 2
    retailPlayer.writeUnsigned(0x40400000, 32); // z = 3
    retailPlayer.writeUnsigned(0, 20); // no velocity, head angles and body yaw
    retailPlayer.writeUnsigned(0, 28); // Move
    retailPlayer.writeFlag(false); // no warp
    retailPlayer.writeUnsigned(31, 5); // energy
    retailPlayer.writeUnsigned(27, 5); // trailing bits from the next ghost
    V12BitStream retailPlayerStream(retailPlayer.data().data(), retailPlayer.data().size());
    V12::PlayerGhostState retailState;
    assert(V12::readPlayerGhostPayload(retailPlayerStream, true, {}, &retailState) &&
           retailState.hasPosition && retailState.position.x == 10 && retailState.position.z == 3 &&
           retailState.soundThreads[0].profileId == 42 &&
           retailState.threads[0].sequence == 17 && !retailState.threads[0].forward &&
           retailState.mountedImages[0].datablockId == 121 && retailState.mountedImages[0].loaded &&
           retailState.mountedImages[0].firing && retailPlayerStream.readUnsigned(5) == 27);

    auto readSeat = [](int parent, int node, bool sendAction) {
        V12BitWriter bits;
        bits.writeUnsigned(0, 2); // datablock and target unchanged
        bits.writeFlag(true);
        bits.writeUnsigned(0, 5); // damage, sounds, threads, images, cloak unchanged
        bits.writeFlag(true); // object mount changed
        bits.writeFlag(parent >= 0);
        if (parent >= 0) {
            bits.writeUnsigned(parent, 10);
            bits.writeUnsigned(node, 5);
        }
        bits.writeFlag(false); // impact unchanged
        bits.writeFlag(sendAction);
        if (sendAction) {
            bits.writeUnsigned(17, 8);
            bits.writeFlag(true); // hold at end
            bits.writeFlag(true); // at end
            bits.writeFlag(false); // not first-person
        }
        bits.writeFlag(false); // arm unchanged
        bits.writeFlag(true); // no movement/energy fields in this fixture
        bits.writeUnsigned(27, 5);
        V12BitStream stream(bits.data().data(), bits.data().size());
        V12::PlayerGhostState update;
        assert(V12::readPlayerGhostPayload(stream, false, {}, &update));
        assert(stream.readUnsigned(5) == 27 && !stream.failed());
        return update;
    };
    retailState.hasHealth = true;
    retailState.health = 62.0f;
    auto aboard = V12::mergePlayerGhostState(retailState, readSeat(0, 31, true));
    assert(aboard.hasMount && aboard.mountParent == 0 && aboard.mountNode == 31 &&
           aboard.hasActionAnim && aboard.actionAnim == 17 && aboard.actionRevision != 0 &&
           aboard.actionHoldAtEnd && aboard.actionAtEnd && aboard.actionAnimPosition == 1.0f);
    assert(aboard.hasPosition && aboard.position.x == 10 && aboard.hasRotation &&
           aboard.rotationW == retailState.rotationW && aboard.health == 62.0f &&
           aboard.energy == retailState.energy && aboard.hasHealth && aboard.hasEnergy);
    auto unchanged = V12::mergePlayerGhostState(aboard, {});
    assert(unchanged.mountParent == 0 && unchanged.actionRevision == aboard.actionRevision);
    auto dismounted = V12::mergePlayerGhostState(unchanged, readSeat(-1, 0, false));
    assert(dismounted.hasMount && dismounted.mountParent == -1 && dismounted.mountNode == 0 &&
           dismounted.position.x == 10 && dismounted.health == 62.0f &&
           dismounted.actionRevision == aboard.actionRevision);

    static_assert(V12::GhostClassCount == 53);
    static_assert(V12::DataBlockClassCount == 54);
    static_assert(V12::EventClassCount == 26);
    static_assert(V12::GhostClassNames[12] == "GameBase");
    static_assert(V12::GhostClassNames[31] == "ShapeBase");
    static_assert(V12::GhostClassNames[47] == "Trigger");
    static_assert(V12::GhostClassNames[49] == "VehicleBlocker");
    static_assert(V12::GhostClassNames[50] == "WaterBlock");
    static_assert(V12::GhostClassNames[51] == "WayPoint");
    static_assert(V12::GhostClassNames[52] == "WheeledVehicle");
    assert(std::string_view(V12::ghostClassName(25)) == "Player");
    assert(std::string_view(V12::dataBlockClassName(30)) == "PlayerData");
    assert(std::string_view(V12::eventClassName(9)) == "RemoteCommandEvent");
    assert(V12::ghostClassName(53) == nullptr);

    V12::EventHeader eventExpected;
    eventExpected.guaranteed = true;
    eventExpected.classId = 9;
    eventExpected.sequence = 73;
    V12BitWriter eventWriter;
    eventWriter.writeFlag(true); // guaranteed-list continuation
    V12::writeEventHeader(eventWriter, true, eventExpected);
    V12BitStream eventStream(eventWriter.data().data(), eventWriter.data().size());
    V12::EventHeader eventActual;
    assert(eventStream.readFlag());
    assert(V12::readEventHeader(eventStream, true, eventActual));
    assert(eventActual.guaranteed);
    assert(eventActual.classId == 9);
    assert(eventActual.sequence == 73);

    V12::NetStringTable strings;
    assert(strings.set(12, "PlayerName"));
    assert(strings.get(12) && *strings.get(12) == "PlayerName");
    assert(!strings.set(4096, "out-of-range"));
    strings.clear();
    assert(strings.get(12) == nullptr);

    V12::GhostTracker ghosts;
    assert(ghosts.create(4, 25));
    assert(!ghosts.create(4, 25));
    assert(ghosts.update(4));
    assert(ghosts.get(4) != nullptr);
    assert(std::string_view(ghosts.get(4)->className) == "Player");
    assert(ghosts.erase(4));
    assert(!ghosts.update(4));
    assert(!ghosts.create(1024, 25));
    assert(!ghosts.create(4, 53));

    V12BitWriter ghostWriter;
    ghostWriter.writeFlag(true); // ghost section present
    ghostWriter.writeUnsigned(0, 3); // ID width = 3 + 0
    ghostWriter.writeFlag(true); // one ghost
    ghostWriter.writeUnsigned(3, 3); // index
    ghostWriter.writeFlag(false); // create
    ghostWriter.writeUnsigned(25, 7); // Player
    ghostWriter.writeFlag(true); // payload callback consumes one bit
    ghostWriter.writeFlag(false); // end ghost list
    V12BitStream ghostStream(ghostWriter.data().data(), ghostWriter.data().size());
    V12::GhostTracker packetGhosts;
    std::vector<V12::GhostUpdate> updates;
    assert(V12::readGhostUpdates(ghostStream, packetGhosts, updates,
        [](V12BitStream& stream, uint16_t, uint16_t, bool) {
            stream.readFlag();
            return !stream.failed();
        }));
    assert(updates.size() == 1 && updates[0].operation == V12::GhostUpdate::Operation::Create);
    assert(packetGhosts.get(3) && packetGhosts.get(3)->classId == 25);
    V12BitWriter ghostUpdateWriter;
    ghostUpdateWriter.writeFlag(true);
    ghostUpdateWriter.writeUnsigned(0, 3);
    ghostUpdateWriter.writeFlag(true);
    ghostUpdateWriter.writeUnsigned(3, 3);
    ghostUpdateWriter.writeFlag(false); // update
    ghostUpdateWriter.writeFlag(false); // payload value
    ghostUpdateWriter.writeFlag(false); // end ghost list
    V12BitStream ghostUpdateStream(ghostUpdateWriter.data().data(),
                                   ghostUpdateWriter.data().size());
    updates.clear();
    assert(V12::readGhostUpdates(ghostUpdateStream, packetGhosts, updates,
        [](V12BitStream& stream, uint16_t, uint16_t, bool) {
            stream.readFlag();
            return !stream.failed();
        }));
    assert(updates.size() == 1 &&
           updates[0].operation == V12::GhostUpdate::Operation::Update);
    V12BitWriter ghostDeleteWriter;
    ghostDeleteWriter.writeFlag(true);
    ghostDeleteWriter.writeUnsigned(0, 3);
    ghostDeleteWriter.writeFlag(true);
    ghostDeleteWriter.writeUnsigned(3, 3);
    ghostDeleteWriter.writeFlag(true); // delete
    V12BitStream ghostDeleteStream(ghostDeleteWriter.data().data(),
                                   ghostDeleteWriter.data().size());
    updates.clear();
    assert(V12::readGhostUpdates(ghostDeleteStream, packetGhosts, updates));
    assert(updates.size() == 1 &&
           updates[0].operation == V12::GhostUpdate::Operation::Delete);
    assert(packetGhosts.get(3) == nullptr);
    // Retransmitted deletes must not be surfaced as duplicate lifecycle events.
    ghostDeleteStream = V12BitStream(ghostDeleteWriter.data().data(),
                                     ghostDeleteWriter.data().size());
    updates.clear();
    assert(V12::readGhostUpdates(ghostDeleteStream, packetGhosts, updates));
    assert(updates.empty());
    // A delete followed by a fresh create at the same index starts a new
    // lifecycle and must not be treated as a stale update.
    V12BitWriter recreateWriter;
    recreateWriter.writeFlag(true);
    recreateWriter.writeUnsigned(0, 3);
    recreateWriter.writeFlag(true);
    recreateWriter.writeUnsigned(3, 3);
    recreateWriter.writeFlag(false);
    recreateWriter.writeUnsigned(25, 7);
    recreateWriter.writeFlag(false);
    recreateWriter.writeFlag(false);
    V12BitStream recreateStream(recreateWriter.data().data(), recreateWriter.data().size());
    assert(V12::readGhostUpdates(recreateStream, packetGhosts, updates,
        [](V12BitStream& stream, uint16_t, uint16_t, bool) {
            stream.readFlag();
            return !stream.failed();
        }));
    assert(updates.size() == 1 &&
           updates[0].operation == V12::GhostUpdate::Operation::Create);
    V12BitWriter playerPayloadWriter;
    playerPayloadWriter.writeFlag(false); // GameBase mask 1
    playerPayloadWriter.writeFlag(false); // GameBase mask 2
    playerPayloadWriter.writeFlag(false); // ShapeBase mask
    playerPayloadWriter.writeFlag(false); // ImpactMask
    playerPayloadWriter.writeFlag(false); // ActionMask
    playerPayloadWriter.writeFlag(false); // ArmAction
    playerPayloadWriter.writeFlag(false); // control-object shortcut
    playerPayloadWriter.writeFlag(false); // MoveMask
    playerPayloadWriter.writeUnsigned(31, 5); // full energy
    V12BitStream playerPayloadStream(playerPayloadWriter.data().data(),
                                     playerPayloadWriter.data().size());
    V12::PlayerGhostState playerState;
    assert(V12::readPlayerGhostPayload(playerPayloadStream, false, {}, &playerState));
    assert(playerState.energy == 100.0f && !playerState.hasRotation);

    V12BitWriter staticShapeWriter;
    staticShapeWriter.writeFlag(false); // GameBase datablock
    staticShapeWriter.writeFlag(false); // GameBase target
    staticShapeWriter.writeFlag(false); // ShapeBase masks
    staticShapeWriter.writeFlag(true); // StaticShape transform
    const float transform[] = {390.018f, 57.5468f, 155.306f, 0, 0, 0};
    staticShapeWriter.writeBits(reinterpret_cast<const uint8_t*>(transform), sizeof(transform) * 8);
    staticShapeWriter.writeFlag(false); // quaternion W sign
    const float padScale[] = {0.5f, 0.5f, 0.5f};
    staticShapeWriter.writeBits(reinterpret_cast<const uint8_t*>(padScale), sizeof(padScale) * 8);
    staticShapeWriter.writeFlag(true);  // powered
    staticShapeWriter.writeUnsigned(0x15, 5);
    V12BitStream staticShapeStream(staticShapeWriter.data().data(),
                                   staticShapeWriter.data().size());
    V12::PlayerGhostState pad;
    assert(V12::readGhostPayload(staticShapeStream, 39, false, {}, &pad));
    assert(pad.hasStaticScale && pad.staticScale.x == 0.5f &&
           pad.staticScale.y == 0.5f && pad.staticScale.z == 0.5f);
    auto mergedPad = V12::mergePlayerGhostState({}, pad);
    mergedPad = V12::mergePlayerGhostState(mergedPad, {});
    assert(mergedPad.hasStaticScale && mergedPad.staticScale.z == 0.5f);
    assert(staticShapeStream.readUnsigned(5) == 0x15 && !staticShapeStream.failed());

    V12BitWriter aiObjectiveWriter;
    aiObjectiveWriter.writeFlag(false); // GameBase datablock
    aiObjectiveWriter.writeFlag(false); // GameBase target
    aiObjectiveWriter.writeFlag(false); // ShapeBase masks
    aiObjectiveWriter.writeFlag(false); // MissionMarker position
    aiObjectiveWriter.writeFlag(false); // AIObjective sphere update
    aiObjectiveWriter.writeUnsigned(0x15, 5);
    V12BitStream aiObjectiveStream(aiObjectiveWriter.data().data(),
                                   aiObjectiveWriter.data().size());
    assert(V12::readGhostPayload(aiObjectiveStream, 0, true, {}));
    assert(aiObjectiveStream.readUnsigned(5) == 0x15 && !aiObjectiveStream.failed());

    V12BitWriter turretWriter;
    turretWriter.writeFlag(false); // GameBase datablock
    turretWriter.writeFlag(false); // GameBase target
    turretWriter.writeFlag(false); // ShapeBase masks
    turretWriter.writeFlag(false); // StaticShape position
    turretWriter.writeFlag(false); // powered
    turretWriter.writeFlag(false); // no capacitor energy update
    turretWriter.writeFlag(false); // not controlled by this client
    turretWriter.writeFlag(true);  // turret orientation update
    turretWriter.writeUnsigned(0x155, 10);
    turretWriter.writeUnsigned(0x2aa, 10);
    turretWriter.writeUnsigned(0x55, 8);
    turretWriter.writeUnsigned(0x16, 5);
    V12BitStream turretStream(turretWriter.data().data(), turretWriter.data().size());
    assert(V12::readGhostPayload(turretStream, 48, false, {}));
    assert(turretStream.readUnsigned(5) == 0x16 && !turretStream.failed());

    V12BitWriter forceFieldWriter;
    forceFieldWriter.writeFlag(false); forceFieldWriter.writeFlag(false);
    forceFieldWriter.writeFlag(true); // initial transform
    for (int i = 0; i < 6; ++i) forceFieldWriter.writeUnsigned(0, 32); // affine position and quaternion xyz
    forceFieldWriter.writeFlag(false); // quaternion sign
    for (int i = 0; i < 3; ++i) forceFieldWriter.writeUnsigned(0, 32); // scale
    forceFieldWriter.writeFlag(false); // state unchanged
    forceFieldWriter.writeUnsigned(0x15, 5);
    V12BitStream forceFieldStream(forceFieldWriter.data().data(), forceFieldWriter.data().size());
    assert(V12::readGhostPayload(forceFieldStream, 11, true, {}));
    assert(forceFieldStream.readUnsigned(5) == 0x15 && !forceFieldStream.failed());

    V12BitWriter forceFieldUpdateWriter;
    forceFieldUpdateWriter.writeFlag(false); forceFieldUpdateWriter.writeFlag(false);
    forceFieldUpdateWriter.writeFlag(false); // no initial transform
    forceFieldUpdateWriter.writeFlag(false); // no transform update
    forceFieldUpdateWriter.writeFlag(true); // state change
    forceFieldUpdateWriter.writeUnsigned(1, 2); // opening
    forceFieldUpdateWriter.writeUnsigned(0, 32); // position
    forceFieldUpdateWriter.writeUnsigned(0x16, 5);
    V12BitStream forceFieldUpdateStream(forceFieldUpdateWriter.data().data(),
                                        forceFieldUpdateWriter.data().size());
    assert(V12::readGhostPayload(forceFieldUpdateStream, 11, false, {}));
    assert(forceFieldUpdateStream.readUnsigned(5) == 0x16 &&
           !forceFieldUpdateStream.failed());

    V12BitWriter precipitationWriter;
    precipitationWriter.writeFlag(false); precipitationWriter.writeFlag(false);
    precipitationWriter.writeFlag(true); // initial state
    precipitationWriter.writeUnsigned(0, 32); // percentage
    precipitationWriter.writeUnsigned(1, 32); // color count
    for (int i = 0; i < 4; ++i) precipitationWriter.writeUnsigned(0xff, 8); // RGBA bytes
    for (int i = 0; i < 3; ++i) precipitationWriter.writeUnsigned(0, 32); // offset speed, min/max velocity
    precipitationWriter.writeUnsigned(0, 32); // max drops
    precipitationWriter.writeUnsigned(0, 32); // max radius
    precipitationWriter.writeFlag(false); // storm initialization
    precipitationWriter.writeFlag(false); // storm show
    precipitationWriter.writeFlag(false); // storm
    precipitationWriter.writeFlag(false); // percentage update
    precipitationWriter.writeUnsigned(0x15, 5);
    V12BitStream precipitationStream(precipitationWriter.data().data(),
                                     precipitationWriter.data().size());
    assert(V12::readGhostPayload(precipitationStream, 26, true, {}));
    assert(precipitationStream.readUnsigned(5) == 0x15 && !precipitationStream.failed());

    V12BitWriter precipitationUpdateWriter;
    precipitationUpdateWriter.writeFlag(false); precipitationUpdateWriter.writeFlag(false);
    precipitationUpdateWriter.writeFlag(false); // no initial state
    precipitationUpdateWriter.writeFlag(true); // storm show
    precipitationUpdateWriter.writeUnsigned(1, 8); // show precipitation
    precipitationUpdateWriter.writeFlag(false); // storm
    precipitationUpdateWriter.writeFlag(false); // percentage update
    precipitationUpdateWriter.writeUnsigned(0x16, 5);
    V12BitStream precipitationUpdateStream(precipitationUpdateWriter.data().data(),
                                           precipitationUpdateWriter.data().size());
    assert(V12::readGhostPayload(precipitationUpdateStream, 26, false, {}));
    assert(precipitationUpdateStream.readUnsigned(5) == 0x16 &&
           !precipitationUpdateStream.failed());

    V12BitWriter baseGhostWriter;
    baseGhostWriter.writeFlag(false); baseGhostWriter.writeFlag(false);
    baseGhostWriter.writeUnsigned(0x15, 5);
    V12BitStream baseGhostStream(baseGhostWriter.data().data(), baseGhostWriter.data().size());
    assert(V12::readGhostPayload(baseGhostStream, 12, false, {}));
    assert(baseGhostStream.readUnsigned(5) == 0x15 && !baseGhostStream.failed());

    V12BitWriter targetedBaseGhostWriter;
    targetedBaseGhostWriter.writeFlag(false); // no datablock update
    targetedBaseGhostWriter.writeFlag(true);  // ExtendedInfoMask
    targetedBaseGhostWriter.writeFlag(true);  // targetId is assigned
    targetedBaseGhostWriter.writeUnsigned(0x12a, 9);
    V12BitStream targetedBaseGhostStream(targetedBaseGhostWriter.data().data(),
                                         targetedBaseGhostWriter.data().size());
    V12::PlayerGhostState targetedBaseGhost;
    assert(V12::readGhostPayload(targetedBaseGhostStream, 12, false, {}, &targetedBaseGhost));
    assert(targetedBaseGhost.hasTargetId && targetedBaseGhost.targetId == 0x12a);

    V12BitWriter clearedBaseGhostWriter;
    clearedBaseGhostWriter.writeFlag(false); // no datablock update
    clearedBaseGhostWriter.writeFlag(true);  // ExtendedInfoMask
    clearedBaseGhostWriter.writeFlag(false); // targetId cleared
    V12BitStream clearedBaseGhostStream(clearedBaseGhostWriter.data().data(),
                                        clearedBaseGhostWriter.data().size());
    V12::PlayerGhostState clearedBaseGhost;
    assert(V12::readGhostPayload(clearedBaseGhostStream, 12, false, {}, &clearedBaseGhost));
    assert(clearedBaseGhost.hasTargetId && clearedBaseGhost.targetId == -1);

    V12BitWriter shapeGhostWriter;
    shapeGhostWriter.writeFlag(false); shapeGhostWriter.writeFlag(false);
    shapeGhostWriter.writeFlag(false); shapeGhostWriter.writeUnsigned(0x15, 5);
    V12BitStream shapeGhostStream(shapeGhostWriter.data().data(), shapeGhostWriter.data().size());
    assert(V12::readGhostPayload(shapeGhostStream, 31, false, {}));
    assert(shapeGhostStream.readUnsigned(5) == 0x15 && !shapeGhostStream.failed());

    V12BitWriter triggerWriter;
    for (int i = 0; i < 3; ++i) triggerWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 3; ++i) triggerWriter.writeUnsigned(0, 32); // quaternion xyz
    triggerWriter.writeFlag(false); // quaternion sign
    for (int i = 0; i < 3; ++i) triggerWriter.writeUnsigned(0, 32); // scale
    triggerWriter.writeUnsigned(0, 32); // point count
    triggerWriter.writeUnsigned(0, 32); // plane count
    triggerWriter.writeUnsigned(0, 32); // edge count
    triggerWriter.writeUnsigned(0x15, 5);
    V12BitStream triggerStream(triggerWriter.data().data(), triggerWriter.data().size());
    assert(V12::readGhostPayload(triggerStream, 47, false, {}));
    assert(triggerStream.readUnsigned(5) == 0x15 && !triggerStream.failed());

    V12BitWriter blockerWriter;
    for (int i = 0; i < 22; ++i) blockerWriter.writeUnsigned(0, 32);
    blockerWriter.writeUnsigned(0x15, 5);
    V12BitStream blockerStream(blockerWriter.data().data(), blockerWriter.data().size());
    assert(V12::readGhostPayload(blockerStream, 49, false, {}));
    assert(blockerStream.readUnsigned(5) == 0x15 && !blockerStream.failed());

    V12BitWriter waterWriter;
    for (int i = 0; i < 6; ++i) waterWriter.writeUnsigned(0, 32); // affine position and quaternion xyz
    waterWriter.writeFlag(false);
    for (int i = 0; i < 3; ++i) waterWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 4; ++i) {
        waterWriter.writeHuffmanString("");
    }
    waterWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 5; ++i) waterWriter.writeUnsigned(0, 32); // density, viscosity, waves, opacity, environment
    waterWriter.writeUnsigned(0, 8); waterWriter.writeFlag(false);
    waterWriter.writeUnsigned(0x15, 5);
    V12BitStream waterStream(waterWriter.data().data(), waterWriter.data().size());
    assert(V12::readGhostPayload(waterStream, 50, false, {}));
    assert(waterStream.readUnsigned(5) == 0x15 && !waterStream.failed());

    V12BitWriter stationFXPersonalInitialWriter;
    stationFXPersonalInitialWriter.writeFlag(false); // GameBase datablock
    stationFXPersonalInitialWriter.writeFlag(false); // GameBase target
    stationFXPersonalInitialWriter.writeFlag(true);  // initial update
    stationFXPersonalInitialWriter.writeFlag(true);  // station object ghost
    stationFXPersonalInitialWriter.writeUnsigned(0x155, 11);
    stationFXPersonalInitialWriter.writeUnsigned(0x15, 5);
    V12BitStream stationFXPersonalInitialStream(
        stationFXPersonalInitialWriter.data().data(),
        stationFXPersonalInitialWriter.data().size());
    assert(V12::readGhostPayload(stationFXPersonalInitialStream, 40, true, {}));
    assert(stationFXPersonalInitialStream.readUnsigned(5) == 0x15 &&
           !stationFXPersonalInitialStream.failed());

    V12BitWriter stationFXVehicleUpdateWriter;
    stationFXVehicleUpdateWriter.writeFlag(false); // GameBase datablock
    stationFXVehicleUpdateWriter.writeFlag(false); // GameBase target
    stationFXVehicleUpdateWriter.writeFlag(false); // InitialUpdateMask
    stationFXVehicleUpdateWriter.writeUnsigned(0x16, 5);
    V12BitStream stationFXVehicleUpdateStream(
        stationFXVehicleUpdateWriter.data().data(),
        stationFXVehicleUpdateWriter.data().size());
    assert(V12::readGhostPayload(stationFXVehicleUpdateStream, 41, false, {}));
    assert(stationFXVehicleUpdateStream.readUnsigned(5) == 0x16 &&
           !stationFXVehicleUpdateStream.failed());

    V12BitWriter stationFXVehicleInitialWriter;
    stationFXVehicleInitialWriter.writeFlag(false); // GameBase datablock
    stationFXVehicleInitialWriter.writeFlag(false); // GameBase target
    stationFXVehicleInitialWriter.writeFlag(true);  // initial update
    stationFXVehicleInitialWriter.writeFlag(false); // no station object ghost
    stationFXVehicleInitialWriter.writeUnsigned(0x17, 5);
    V12BitStream stationFXVehicleInitialStream(
        stationFXVehicleInitialWriter.data().data(),
        stationFXVehicleInitialWriter.data().size());
    assert(V12::readGhostPayload(stationFXVehicleInitialStream, 41, true, {}));
    assert(stationFXVehicleInitialStream.readUnsigned(5) == 0x17 &&
           !stationFXVehicleInitialStream.failed());

    V12BitWriter fireballAtmosphereInitialWriter;
    fireballAtmosphereInitialWriter.writeFlag(false); // GameBase datablock
    fireballAtmosphereInitialWriter.writeFlag(false); // GameBase target
    fireballAtmosphereInitialWriter.writeFlag(true);  // initial update
    for (int i = 0; i < 9; ++i)
        fireballAtmosphereInitialWriter.writeUnsigned(0, 32);
    fireballAtmosphereInitialWriter.writeUnsigned(0x18, 5);
    V12BitStream fireballAtmosphereInitialStream(
        fireballAtmosphereInitialWriter.data().data(),
        fireballAtmosphereInitialWriter.data().size());
    assert(V12::readGhostPayload(fireballAtmosphereInitialStream, 8, true, {}));
    assert(fireballAtmosphereInitialStream.readUnsigned(5) == 0x18 &&
           !fireballAtmosphereInitialStream.failed());

    V12BitWriter fireballAtmosphereUpdateWriter;
    fireballAtmosphereUpdateWriter.writeFlag(false); // GameBase datablock
    fireballAtmosphereUpdateWriter.writeFlag(false); // GameBase target
    fireballAtmosphereUpdateWriter.writeFlag(false); // no initial parameters
    fireballAtmosphereUpdateWriter.writeUnsigned(0x19, 5);
    V12BitStream fireballAtmosphereUpdateStream(
        fireballAtmosphereUpdateWriter.data().data(),
        fireballAtmosphereUpdateWriter.data().size());
    assert(V12::readGhostPayload(fireballAtmosphereUpdateStream, 8, false, {}));
    assert(fireballAtmosphereUpdateStream.readUnsigned(5) == 0x19 &&
           !fireballAtmosphereUpdateStream.failed());

    V12BitWriter sunWriter;
    sunWriter.writeFlag(true); // texture update
    for (int i = 0; i < 5; ++i) sunWriter.writeHuffmanString("special/sunFlare");
    sunWriter.writeFlag(true); // lighting update
    for (int i = 0; i < 19; ++i) sunWriter.writeUnsigned(0, 32);
    sunWriter.writeUnsigned(0x15, 5); // unaligned sentinel
    V12BitStream sunStream(sunWriter.data().data(), sunWriter.data().size());
    assert(V12::readGhostPayload(sunStream, 42, false, {}));
    assert(sunStream.readUnsigned(5) == 0x15 && !sunStream.failed());

    V12BitWriter skyWriter;
    skyWriter.writeFlag(true); // initial update
    skyWriter.writeHuffmanString("sky/materials");
    for (int i = 0; i < 3; ++i) skyWriter.writeUnsigned(0, 32); // fog color
    skyWriter.writeUnsigned(1, 32); // one fog volume
    skyWriter.writeUnsigned(1, 8); // use sky textures
    skyWriter.writeUnsigned(0, 8); // render bottom texture
    for (int i = 0; i < 3; ++i) skyWriter.writeUnsigned(0, 32); // solid color
    skyWriter.writeUnsigned(1, 8); // effect precipitation
    for (int i = 0; i < 6; ++i) skyWriter.writeUnsigned(0, 32); // fog volume
    for (int i = 0; i < 3; ++i) {
        skyWriter.writeHuffmanString("");
        skyWriter.writeUnsigned(0, 32); // cloud height
        skyWriter.writeUnsigned(0, 32); // cloud speed
    }
    for (int i = 0; i < 3; ++i) skyWriter.writeUnsigned(0, 32); // wind velocity
    skyWriter.writeUnsigned(0, 32); // storm current
    skyWriter.writeFlag(true); // storm initialization
    for (int i = 0; i < 5; ++i) skyWriter.writeUnsigned(0, 32);
    skyWriter.writeFlag(true); skyWriter.writeUnsigned(1, 8); // storm clouds
    skyWriter.writeFlag(true); skyWriter.writeUnsigned(0, 8); // storm fog
    skyWriter.writeFlag(true); skyWriter.writeUnsigned(0, 32); skyWriter.writeUnsigned(0, 32);
    skyWriter.writeFlag(true); skyWriter.writeUnsigned(0, 32); skyWriter.writeUnsigned(0, 32);
    skyWriter.writeFlag(true); for (int i = 0; i < 3; ++i) skyWriter.writeUnsigned(0, 32);
    skyWriter.writeFlag(true); for (int i = 0; i < 4; ++i) skyWriter.writeUnsigned(0, 32);
    skyWriter.writeFlag(true); for (int i = 0; i < 3; ++i) skyWriter.writeUnsigned(0, 32);
    skyWriter.writeUnsigned(0x15, 5);
    V12BitStream skyStream(skyWriter.data().data(), skyWriter.data().size());
    assert(V12::readGhostPayload(skyStream, 35, true, {}));
    assert(skyStream.readUnsigned(5) == 0x15 && !skyStream.failed());

    V12BitWriter terrainWriter;
    terrainWriter.writeFlag(true); // initial update
    terrainWriter.writeUnsigned(0, 32); // CRC
    terrainWriter.writeHuffmanString("terrain.ter");
    terrainWriter.writeHuffmanString("detail");
    terrainWriter.writeUnsigned(0, 32); // square size
    terrainWriter.writeUnsigned(2, 32); // empty-square run count
    terrainWriter.writeUnsigned(0, 32); terrainWriter.writeUnsigned(1, 32);
    terrainWriter.writeUnsigned(0x16, 5);
    V12BitStream terrainStream(terrainWriter.data().data(), terrainWriter.data().size());
    assert(V12::readGhostPayload(terrainStream, 45, true, {}));
    assert(terrainStream.readUnsigned(5) == 0x16 && !terrainStream.failed());

    V12BitWriter terrainUpdateWriter;
    terrainUpdateWriter.writeFlag(false); // not initial
    terrainUpdateWriter.writeFlag(true); // empty mask
    terrainUpdateWriter.writeUnsigned(1, 32);
    terrainUpdateWriter.writeUnsigned(0, 32);
    terrainUpdateWriter.writeUnsigned(0x17, 5);
    V12BitStream terrainUpdateStream(terrainUpdateWriter.data().data(),
                                     terrainUpdateWriter.data().size());
    assert(V12::readGhostPayload(terrainUpdateStream, 45, false, {}));
    assert(terrainUpdateStream.readUnsigned(5) == 0x17 && !terrainUpdateStream.failed());

    V12BitWriter terrainBadCountWriter;
    terrainBadCountWriter.writeFlag(false);
    terrainBadCountWriter.writeFlag(true);
    terrainBadCountWriter.writeUnsigned(0xffffffffu, 32);
    V12BitStream terrainBadCountStream(terrainBadCountWriter.data().data(),
                                       terrainBadCountWriter.data().size());
    assert(!V12::readGhostPayload(terrainBadCountStream, 45, false, {}));

    V12BitWriter tsStaticWriter;
    for (int i = 0; i < 16; ++i) tsStaticWriter.writeUnsigned(0, 32); // MatrixF
    for (int i = 0; i < 3; ++i) tsStaticWriter.writeUnsigned(0, 32); // scale
    tsStaticWriter.writeHuffmanString("props/wall.dts"); // shape name
    tsStaticWriter.writeUnsigned(0x15, 5); // aligned sentinel
    V12BitStream tsStaticStream(tsStaticWriter.data().data(),
                                tsStaticWriter.data().size());
    assert(V12::readGhostPayload(tsStaticStream, 43, false, {}));
    assert(tsStaticStream.readUnsigned(5) == 0x15 && !tsStaticStream.failed());

    V12BitWriter bombWriter;
    bombWriter.writeFlag(false); // GameBase datablock
    bombWriter.writeFlag(false); // GameBase target
    bombWriter.writeFlag(false); // non-full bomb state
    bombWriter.writeFlag(false); // no bounce position
    bombWriter.writeFlag(false); // no endpoint
    bombWriter.writeUnsigned(0x12, 5);
    V12BitStream bombStream(bombWriter.data().data(), bombWriter.data().size());
    assert(V12::readGhostPayload(bombStream, 3, false, {}));
    assert(bombStream.readUnsigned(5) == 0x12 && !bombStream.failed());
    V12BitWriter seekerWriter;
    seekerWriter.writeFlag(false); // GameBase datablock
    seekerWriter.writeFlag(false); // GameBase target
    seekerWriter.writeFlag(false); // non-full state
    seekerWriter.writeFlag(false); // no explosion
    for (int i = 0; i < 6; ++i) seekerWriter.writeUnsigned(0, 32);
    seekerWriter.writeFlag(false); // no target info
    seekerWriter.writeUnsigned(0x12, 5);
    V12BitStream seekerStream(seekerWriter.data().data(), seekerWriter.data().size());
    assert(V12::readGhostPayload(seekerStream, 30, false, {}));
    assert(seekerStream.readUnsigned(5) == 0x12 && !seekerStream.failed());
    V12BitWriter elfWriter;
    elfWriter.writeFlag(false); elfWriter.writeFlag(false);
    elfWriter.writeFlag(false); elfWriter.writeUnsigned(0x12, 5);
    V12BitStream elfStream(elfWriter.data().data(), elfWriter.data().size());
    assert(V12::readGhostPayload(elfStream, 6, false, {}));
    assert(elfStream.readUnsigned(5) == 0x12 && !elfStream.failed());
    V12BitWriter repairWriter;
    repairWriter.writeFlag(false); repairWriter.writeFlag(false);
    repairWriter.writeFlag(false); repairWriter.writeUnsigned(0x12, 5);
    V12BitStream repairStream(repairWriter.data().data(), repairWriter.data().size());
    assert(V12::readGhostPayload(repairStream, 28, false, {}));
    assert(repairStream.readUnsigned(5) == 0x12 && !repairStream.failed());
    V12BitWriter targetWriter;
    targetWriter.writeFlag(false); targetWriter.writeFlag(false);
    targetWriter.writeFlag(false); // InitialUpdateMask
    targetWriter.writeFlag(false); // no source object
    for (int i = 0; i < 6; ++i) targetWriter.writeUnsigned(0, 32);
    targetWriter.writeFlag(false); // not truncated
    targetWriter.writeUnsigned(0x12, 5);
    V12BitStream targetStream(targetWriter.data().data(), targetWriter.data().size());
    assert(V12::readGhostPayload(targetStream, 44, false, {}));
    assert(targetStream.readUnsigned(5) == 0x12 && !targetStream.failed());

    V12BitWriter shockwaveWriter;
    shockwaveWriter.writeFlag(false); // GameBase datablock
    shockwaveWriter.writeFlag(false); // GameBase target
    shockwaveWriter.writeFlag(true);  // position/normal present
    for (int i = 0; i < 6; ++i) shockwaveWriter.writeUnsigned(0, 32);
    shockwaveWriter.writeUnsigned(0x12, 5);
    V12BitStream shockwaveStream(shockwaveWriter.data().data(),
                                 shockwaveWriter.data().size());
    assert(V12::readGhostPayload(shockwaveStream, 33, false, {}));
    assert(shockwaveStream.readUnsigned(5) == 0x12 && !shockwaveStream.failed());

    V12BitWriter splashWriter;
    splashWriter.writeFlag(false); // GameBase datablock
    splashWriter.writeFlag(false); // GameBase target
    splashWriter.writeFlag(true);  // position present
    for (int i = 0; i < 3; ++i) splashWriter.writeUnsigned(0, 32);
    splashWriter.writeUnsigned(0x12, 5);
    V12BitStream splashStream(splashWriter.data().data(), splashWriter.data().size());
    assert(V12::readGhostPayload(splashStream, 38, false, {}));
    assert(splashStream.readUnsigned(5) == 0x12 && !splashStream.failed());

    V12BitWriter splashDataWriter;
    for (int i = 0; i < 3 + 4 + 1 + 1 + 9; ++i) splashDataWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 4; ++i) splashDataWriter.writeFlag(false); // explosion + emitters
    for (int i = 0; i < 4 + 4; ++i) splashDataWriter.writeUnsigned(0, 32);
    splashDataWriter.writeHuffmanString("");
    splashDataWriter.writeHuffmanString("");
    splashDataWriter.writeUnsigned(0x12, 5);
    V12BitStream splashDataStream(splashDataWriter.data().data(), splashDataWriter.data().size());
    V12::DecodedDataBlock splashData;
    assert(V12::readDataBlockPayload(splashDataStream, 43, &splashData));
    assert(splashData.hasSplash && splashData.splash.numSegments == 0);
    assert(splashDataStream.readUnsigned(5) == 0x12 && !splashDataStream.failed());

    V12BitWriter missionAreaWriter;
    missionAreaWriter.writeFlag(true); // area update
    for (int i = 0; i < 4; ++i) missionAreaWriter.writeUnsigned(0, 32);
    missionAreaWriter.writeUnsigned(0, 32); // flight ceiling
    missionAreaWriter.writeUnsigned(0, 32); // flight ceiling range
    missionAreaWriter.writeUnsigned(0x12, 5);
    V12BitStream missionAreaStream(missionAreaWriter.data().data(),
                                   missionAreaWriter.data().size());
    assert(V12::readGhostPayload(missionAreaStream, 21, false, {}));
    assert(missionAreaStream.readUnsigned(5) == 0x12 && !missionAreaStream.failed());

    V12BitWriter simpleNetObjectWriter;
    simpleNetObjectWriter.writeHuffmanString("Hello World!");
    simpleNetObjectWriter.writeUnsigned(0x12, 5);
    V12BitStream simpleNetObjectStream(simpleNetObjectWriter.data().data(),
                                       simpleNetObjectWriter.data().size());
    assert(V12::readGhostPayload(simpleNetObjectStream, 34, false, {}));
    assert(simpleNetObjectStream.readUnsigned(5) == 0x12 &&
           !simpleNetObjectStream.failed());

    V12BitWriter linearFlareInitialWriter;
    linearFlareInitialWriter.writeFlag(false); // GameBase datablock
    linearFlareInitialWriter.writeFlag(false); // GameBase target
    linearFlareInitialWriter.writeFlag(true);  // InitialUpdateMask
    linearFlareInitialWriter.writeFlag(false); // live projectile
    linearFlareInitialWriter.writeUnsigned(0, 2); // compressed-point delta size
    for (int i = 0; i < 3; ++i) {
        linearFlareInitialWriter.writeFlag(false);
        linearFlareInitialWriter.writeUnsigned(0, 15);
    }
    linearFlareInitialWriter.writeUnsigned(0, 15); // direction phi
    linearFlareInitialWriter.writeUnsigned(0, 14); // direction theta
    linearFlareInitialWriter.writeUnsigned(0, 9); // current tick
    linearFlareInitialWriter.writeFlag(false); // no source
    linearFlareInitialWriter.writeFlag(false); // no vehicle
    linearFlareInitialWriter.writeUnsigned(0x12, 5);
    V12BitStream linearFlareInitialStream(linearFlareInitialWriter.data().data(),
                                           linearFlareInitialWriter.data().size());
    assert(V12::readGhostPayload(linearFlareInitialStream, 18, true, {}));
    assert(linearFlareInitialStream.readUnsigned(5) == 0x12 &&
           !linearFlareInitialStream.failed());

    V12BitWriter linearFlareUpdateWriter;
    linearFlareUpdateWriter.writeFlag(false); // GameBase datablock
    linearFlareUpdateWriter.writeFlag(false); // GameBase target
    linearFlareUpdateWriter.writeFlag(false); // non-initial update
    linearFlareUpdateWriter.writeUnsigned(0, 2); // compressed-point delta size
    for (int i = 0; i < 3; ++i) {
        linearFlareUpdateWriter.writeFlag(false);
        linearFlareUpdateWriter.writeUnsigned(0, 15);
    }
    linearFlareUpdateWriter.writeUnsigned(0, 15); // direction phi
    linearFlareUpdateWriter.writeUnsigned(0, 14); // direction theta
    linearFlareUpdateWriter.writeFlag(false); // no decal
    linearFlareUpdateWriter.writeUnsigned(0x12, 5);
    V12BitStream linearFlareUpdateStream(linearFlareUpdateWriter.data().data(),
                                          linearFlareUpdateWriter.data().size());
    assert(V12::readGhostPayload(linearFlareUpdateStream, 18, false, {}));
    assert(linearFlareUpdateStream.readUnsigned(5) == 0x12 &&
           !linearFlareUpdateStream.failed());

    V12BitWriter shockLanceBeamWriter;
    shockLanceBeamWriter.writeFlag(false); shockLanceBeamWriter.writeFlag(false);
    shockLanceBeamWriter.writeFlag(false); // no target
    shockLanceBeamWriter.writeFlag(true);
    for (uint32_t value : {0x3f800000u, 0x40000000u, 0x40400000u,
                           0x41300000u, 0x41400000u, 0x41500000u})
        shockLanceBeamWriter.writeUnsigned(value, 32);
    shockLanceBeamWriter.writeFlag(true); // hit object
    shockLanceBeamWriter.writeFlag(false); // no source
    shockLanceBeamWriter.writeUnsigned(0x14, 5);
    V12BitStream shockLanceBeamStream(shockLanceBeamWriter.data().data(),
                                      shockLanceBeamWriter.data().size());
    V12::PlayerGhostState shockLanceState;
    std::vector<V12::ProjectileImpact> shockLanceImpacts;
    assert(V12::readGhostPayload(shockLanceBeamStream, 32, true, {}, &shockLanceState,
                                 &shockLanceImpacts));
    assert(shockLanceState.hasBeam && shockLanceState.beamStart.x == 1.0f &&
           shockLanceState.beamEnd.z == 13.0f && shockLanceImpacts.size() == 1);
    assert(shockLanceBeamStream.readUnsigned(5) == 0x14 && !shockLanceBeamStream.failed());

    V12BitWriter sniperInitialWriter;
    sniperInitialWriter.writeFlag(false); // GameBase datablock
    sniperInitialWriter.writeFlag(false); // GameBase target
    sniperInitialWriter.writeFlag(true);  // InitialUpdateMask
    sniperInitialWriter.writeUnsigned(0, 7); // energy percentage
    for (int i = 0; i < 6; ++i) sniperInitialWriter.writeUnsigned(0, 32);
    sniperInitialWriter.writeFlag(false); // not truncated
    sniperInitialWriter.writeFlag(false); // did not hit water
    sniperInitialWriter.writeFlag(false); // no source
    sniperInitialWriter.writeUnsigned(0x12, 5);
    V12BitStream sniperInitialStream(sniperInitialWriter.data().data(),
                                     sniperInitialWriter.data().size());
    assert(V12::readGhostPayload(sniperInitialStream, 36, true, {}));
    assert(sniperInitialStream.readUnsigned(5) == 0x12 &&
           !sniperInitialStream.failed());

    V12BitWriter sniperUpdateWriter;
    sniperUpdateWriter.writeFlag(false); // GameBase datablock
    sniperUpdateWriter.writeFlag(false); // GameBase target
    sniperUpdateWriter.writeFlag(false); // non-initial update
    sniperUpdateWriter.writeFlag(false); // no source
    for (int i = 0; i < 6; ++i) sniperUpdateWriter.writeUnsigned(0, 32);
    sniperUpdateWriter.writeFlag(false); // not truncated
    sniperUpdateWriter.writeUnsigned(0x12, 5);
    V12BitStream sniperUpdateStream(sniperUpdateWriter.data().data(),
                                    sniperUpdateWriter.data().size());
    assert(V12::readGhostPayload(sniperUpdateStream, 36, false, {}));
    assert(sniperUpdateStream.readUnsigned(5) == 0x12 &&
           !sniperUpdateStream.failed());

    V12BitWriter flyingVehicleWriter;
    flyingVehicleWriter.writeFlag(false); // GameBase datablock
    flyingVehicleWriter.writeFlag(false); // GameBase target
    flyingVehicleWriter.writeFlag(false); // ShapeBase masks
    flyingVehicleWriter.writeFlag(false); // jetting
    flyingVehicleWriter.writeFlag(true);  // Vehicle control shortcut
    flyingVehicleWriter.writeFlag(true);  // FlyingVehicle control shortcut
    flyingVehicleWriter.writeUnsigned(0x12, 5);
    V12BitStream flyingVehicleStream(flyingVehicleWriter.data().data(),
                                     flyingVehicleWriter.data().size());
    assert(V12::readGhostPayload(flyingVehicleStream, 10, false, {}));
    assert(flyingVehicleStream.readUnsigned(5) == 0x12 && !flyingVehicleStream.failed());

    for (const uint16_t classId : {uint16_t(7), uint16_t(9), uint16_t(13)}) {
        V12BitWriter grenadeWriter;
        grenadeWriter.writeFlag(false); // GameBase datablock
        grenadeWriter.writeFlag(false); // GameBase target
        grenadeWriter.writeFlag(false); // non-initial update
        grenadeWriter.writeFlag(false); // no bounce
        grenadeWriter.writeFlag(false); // no explosion
        grenadeWriter.writeUnsigned(0x11, 5);
        V12BitStream grenadeStream(grenadeWriter.data().data(),
                                   grenadeWriter.data().size());
        assert(V12::readGhostPayload(grenadeStream, classId, false, {}));
        assert(grenadeStream.readUnsigned(5) == 0x11 && !grenadeStream.failed());
    }

    for (const uint16_t classId : {uint16_t(7), uint16_t(9), uint16_t(13)}) {
        V12BitWriter grenadeInitialWriter;
        grenadeInitialWriter.writeFlag(false); // GameBase datablock
        grenadeInitialWriter.writeFlag(false); // GameBase target
        grenadeInitialWriter.writeFlag(true);  // InitialUpdateMask
        for (int i = 0; i < 6; ++i) grenadeInitialWriter.writeUnsigned(0, 32);
        grenadeInitialWriter.writeUnsigned(0, 12); // current tick
        grenadeInitialWriter.writeFlag(false); // quick splash
        grenadeInitialWriter.writeFlag(false); // no explosion
        grenadeInitialWriter.writeFlag(false); // no source
        grenadeInitialWriter.writeFlag(false); // no vehicle
        grenadeInitialWriter.writeUnsigned(0x12, 5);
        V12BitStream grenadeInitialStream(grenadeInitialWriter.data().data(),
                                           grenadeInitialWriter.data().size());
        assert(V12::readGhostPayload(grenadeInitialStream, classId, true, {}));
        assert(grenadeInitialStream.readUnsigned(5) == 0x12 &&
               !grenadeInitialStream.failed());
    }

    for (const uint16_t classId : {uint16_t(18), uint16_t(19), uint16_t(46)}) {
        V12BitWriter linearInitialWriter;
        linearInitialWriter.writeFlag(false); // GameBase datablock
        linearInitialWriter.writeFlag(false); // GameBase target
        linearInitialWriter.writeFlag(true);  // InitialUpdateMask
        linearInitialWriter.writeFlag(false); // live projectile
        linearInitialWriter.writeUnsigned(0, 2); // compressed-point delta size
        for (int i = 0; i < 3; ++i) {
            linearInitialWriter.writeFlag(false);
            linearInitialWriter.writeUnsigned(0, 15);
        }
        linearInitialWriter.writeUnsigned(0, 15); // direction phi
        linearInitialWriter.writeUnsigned(0, 14); // direction theta
        linearInitialWriter.writeUnsigned(0, 9); // current tick
        linearInitialWriter.writeFlag(false); // no source
        linearInitialWriter.writeFlag(false); // no vehicle
        linearInitialWriter.writeUnsigned(0x13, 5);
        V12BitStream linearInitialStream(linearInitialWriter.data().data(),
                                          linearInitialWriter.data().size());
        assert(V12::readGhostPayload(linearInitialStream, classId, true, {}));
        assert(linearInitialStream.readUnsigned(5) == 0x13 &&
               !linearInitialStream.failed());
    }

    V12BitWriter lightningWriter;
    lightningWriter.writeFlag(false); // GameBase datablock
    lightningWriter.writeFlag(false); // GameBase target
    lightningWriter.writeFlag(false); // no initial update
    lightningWriter.writeUnsigned(0x12, 5);
    V12BitStream lightningStream(lightningWriter.data().data(),
                                 lightningWriter.data().size());
    assert(V12::readGhostPayload(lightningStream, 17, false, {}));
    assert(lightningStream.readUnsigned(5) == 0x12 && !lightningStream.failed());

    V12BitWriter particleWriter;
    particleWriter.writeFlag(false); // GameBase datablock
    particleWriter.writeFlag(false); // GameBase target
    for (int i = 0; i < 19; ++i) particleWriter.writeUnsigned(0, 32);
    particleWriter.writeFlag(false); // no emitter datablock
    particleWriter.writeUnsigned(0x13, 5);
    V12BitStream particleStream(particleWriter.data().data(),
                                particleWriter.data().size());
    assert(V12::readGhostPayload(particleStream, 23, false, {}));
    assert(particleStream.readUnsigned(5) == 0x13 && !particleStream.failed());

    V12BitWriter scopeAlwaysWriter;
    scopeAlwaysWriter.writeFlag(false); // ShapeBase GameBase datablock
    scopeAlwaysWriter.writeFlag(false); // ShapeBase GameBase target
    scopeAlwaysWriter.writeFlag(false); // ShapeBase masks
    scopeAlwaysWriter.writeFlag(false); // no position update
    scopeAlwaysWriter.writeFlag(false); // not powered
    scopeAlwaysWriter.writeUnsigned(0x14, 5);
    V12BitStream scopeAlwaysStream(scopeAlwaysWriter.data().data(),
                                   scopeAlwaysWriter.data().size());
    assert(V12::readGhostPayload(scopeAlwaysStream, 29, false, {}));
    assert(scopeAlwaysStream.readUnsigned(5) == 0x14 && !scopeAlwaysStream.failed());

    V12BitWriter tracerWriter;
    tracerWriter.writeFlag(false); // GameBase datablock
    tracerWriter.writeFlag(false); // GameBase target
    tracerWriter.writeFlag(false); // non-initial update
    tracerWriter.writeUnsigned(0, 2); // compressed-point delta size
    for (int i = 0; i < 3; ++i) {
        tracerWriter.writeFlag(false);
        tracerWriter.writeUnsigned(0, 15);
    }
    tracerWriter.writeUnsigned(0, 15); // direction phi
    tracerWriter.writeUnsigned(0, 14); // direction theta
    tracerWriter.writeFlag(false); // no decal
    tracerWriter.writeUnsigned(0x15, 5);
    V12BitStream tracerStream(tracerWriter.data().data(), tracerWriter.data().size());
    assert(V12::readGhostPayload(tracerStream, 46, false, {}));
    assert(tracerStream.readUnsigned(5) == 0x15 && !tracerStream.failed());

    V12BitWriter audioEmitterWriter;
    audioEmitterWriter.writeFlag(false); // initial update
    audioEmitterWriter.writeFlag(false); // no transform
    audioEmitterWriter.writeFlag(false); // no profile
    audioEmitterWriter.writeFlag(false); // no description
    audioEmitterWriter.writeFlag(true);  // filename
    audioEmitterWriter.writeHuffmanString("audio.wav");
    for (int i = 0; i < 15; ++i) audioEmitterWriter.writeFlag(false);
    audioEmitterWriter.writeUnsigned(0x14, 5);
    V12BitStream audioEmitterStream(audioEmitterWriter.data().data(),
                                    audioEmitterWriter.data().size());
    assert(V12::readGhostPayload(audioEmitterStream, 1, false, {}));
    assert(audioEmitterStream.readUnsigned(5) == 0x14 &&
           !audioEmitterStream.failed());

    V12BitWriter beaconWriter;
    beaconWriter.writeFlag(false); beaconWriter.writeFlag(false);
    beaconWriter.writeFlag(false); // ShapeBase masks
    beaconWriter.writeFlag(false); // no position update
    beaconWriter.writeFlag(false); // not powered
    beaconWriter.writeFlag(true); beaconWriter.writeUnsigned(2, 2);
    beaconWriter.writeUnsigned(0x16, 5);
    V12BitStream beaconStream(beaconWriter.data().data(), beaconWriter.data().size());
    assert(V12::readGhostPayload(beaconStream, 2, false, {}));
    assert(beaconStream.readUnsigned(5) == 0x16 && !beaconStream.failed());

    V12BitWriter debrisWriter;
    debrisWriter.writeFlag(false); debrisWriter.writeFlag(false); // GameBase
    for (int i = 0; i < 6; ++i) debrisWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 4; ++i) debrisWriter.writeUnsigned(0, 8);
    for (int i = 0; i < 6; ++i) debrisWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 2; ++i) debrisWriter.writeUnsigned(0, 8);
    for (int i = 0; i < 3; ++i) debrisWriter.writeUnsigned(0, 32);
    debrisWriter.writeUnsigned(0, 8);
    debrisWriter.writeFlag(false); debrisWriter.writeHuffmanString("debris");
    debrisWriter.writeFlag(true); debrisWriter.writeUnsigned(0, 8);
    debrisWriter.writeHuffmanString("_variant");
    for (int i = 0; i < 3; ++i) debrisWriter.writeFlag(false);
    debrisWriter.writeUnsigned(0x17, 5);
    V12BitStream debrisStream(debrisWriter.data().data(), debrisWriter.data().size());
    debrisStream.setStringBuffer(true);
    assert(V12::readGhostPayload(debrisStream, 5, false, {}));
    assert(debrisStream.readUnsigned(5) == 0x17 && !debrisStream.failed());

    V12BitWriter physicalZoneInitialWriter;
    physicalZoneInitialWriter.writeFlag(true); // initial update
    for (int i = 0; i < 16; ++i) physicalZoneInitialWriter.writeUnsigned(0, 32);
    for (int i = 0; i < 3; ++i) physicalZoneInitialWriter.writeUnsigned(0, 32); // scale
    physicalZoneInitialWriter.writeUnsigned(0, 32); // point count
    physicalZoneInitialWriter.writeUnsigned(0, 32); // plane count
    physicalZoneInitialWriter.writeUnsigned(0, 32); // edge count
    physicalZoneInitialWriter.writeUnsigned(0, 32); // velocity mod
    physicalZoneInitialWriter.writeUnsigned(0, 32); // gravity mod
    for (int i = 0; i < 3; ++i) physicalZoneInitialWriter.writeUnsigned(0, 32);
    physicalZoneInitialWriter.writeFlag(false); // inactive
    physicalZoneInitialWriter.writeUnsigned(0x18, 5);
    V12BitStream physicalZoneInitialStream(physicalZoneInitialWriter.data().data(),
                                           physicalZoneInitialWriter.data().size());
    assert(V12::readGhostPayload(physicalZoneInitialStream, 24, true, {}));
    assert(physicalZoneInitialStream.readUnsigned(5) == 0x18 &&
           !physicalZoneInitialStream.failed());

    V12BitWriter physicalZoneUpdateWriter;
    physicalZoneUpdateWriter.writeFlag(false); // non-initial update
    physicalZoneUpdateWriter.writeFlag(true); // active
    physicalZoneUpdateWriter.writeUnsigned(0x19, 5);
    V12BitStream physicalZoneUpdateStream(physicalZoneUpdateWriter.data().data(),
                                          physicalZoneUpdateWriter.data().size());
    assert(V12::readGhostPayload(physicalZoneUpdateStream, 24, false, {}));
    assert(physicalZoneUpdateStream.readUnsigned(5) == 0x19 &&
           !physicalZoneUpdateStream.failed());

    V12BitWriter shockLanceInitialWriter;
    shockLanceInitialWriter.writeFlag(false); // GameBase datablock
    shockLanceInitialWriter.writeFlag(false); // GameBase target
    shockLanceInitialWriter.writeFlag(false); // no target
    shockLanceInitialWriter.writeFlag(true); // initial update
    for (int i = 0; i < 6; ++i) shockLanceInitialWriter.writeUnsigned(0, 32);
    shockLanceInitialWriter.writeFlag(false); // no hit object
    shockLanceInitialWriter.writeFlag(false); // no source object
    shockLanceInitialWriter.writeUnsigned(0x1a, 5);
    V12BitStream shockLanceInitialStream(shockLanceInitialWriter.data().data(),
                                         shockLanceInitialWriter.data().size());
    assert(V12::readGhostPayload(shockLanceInitialStream, 32, true, {}));
    assert(shockLanceInitialStream.readUnsigned(5) == 0x1a &&
           !shockLanceInitialStream.failed());

    V12BitWriter shockLanceUpdateWriter;
    shockLanceUpdateWriter.writeFlag(false); // GameBase datablock
    shockLanceUpdateWriter.writeFlag(false); // GameBase target
    shockLanceUpdateWriter.writeFlag(false); // no target
    shockLanceUpdateWriter.writeFlag(false); // no initial update
    shockLanceUpdateWriter.writeUnsigned(0x1b, 5);
    V12BitStream shockLanceUpdateStream(shockLanceUpdateWriter.data().data(),
                                        shockLanceUpdateWriter.data().size());
    assert(V12::readGhostPayload(shockLanceUpdateStream, 32, false, {}));
    assert(shockLanceUpdateStream.readUnsigned(5) == 0x1b &&
           !shockLanceUpdateStream.failed());

    auto challenge = V12::buildConnectChallengeRequest(V12::ProtocolVersion, 0x12345678);
    assert(challenge.size() >= 10 && challenge[0] == V12::OobConnectChallengeRequest);
    assert(challenge[1] == 0x33 && challenge[2] == 0x00 && challenge[3] == 0x00);
    assert(challenge[5] == 0x78 && challenge[8] == 0x12);
    auto passwordChallenge = V12::buildConnectChallengeRequest(
        V12::ProtocolVersion, 17, "secret");
    V12BitStream passwordStream(passwordChallenge.data() + 9,
                                passwordChallenge.size() - 9);
    assert(passwordStream.readHuffmanString() == "secret");
    assert(!passwordStream.readFlag() && !passwordStream.failed());
    auto connect = V12::buildConnectRequest(7, 9, V12::ProtocolVersion, false,
        {"Observer", "Male Human", "beagle", "male1", "1.0"});
    assert(connect.size() > 18 && connect[0] == V12::OobConnectRequest);
    V12BitStream connectStream(connect.data() + 1, connect.size() - 1);
    assert(connectStream.readU32() == 7);
    assert(connectStream.readU32() == 9);
    assert(connectStream.readU32() == V12::ProtocolVersion);
    assert(!connectStream.readFlag());
    assert(connectStream.readU32() == 5);
    assert(connectStream.readHuffmanString() == "Observer");
    assert(connectStream.readHuffmanString() == "Male Human");
    assert(connectStream.readHuffmanString() == "beagle");
    assert(connectStream.readHuffmanString() == "male1");
    assert(connectStream.readHuffmanString() == "1.0");
    assert(!connectStream.failed());
    const uint8_t challengeResponse[] = {
        30, 0x33, 0x00, 0x00, 0x00, 0x78, 0x56, 0x34, 0x12,
        0xef, 0xcd, 0xab, 0x90,
    };
    V12::ConnectChallengeResponse parsedChallenge;
    assert(V12::readConnectChallengeResponse(
        challengeResponse, sizeof(challengeResponse), parsedChallenge));
    assert(parsedChallenge.protocolVersion == V12::ProtocolVersion);
    assert(parsedChallenge.serverSequence == 0x12345678);
    assert(parsedChallenge.clientSequence == 0x90abcdef);
    assert(!V12::readConnectChallengeResponse(
        challengeResponse, sizeof(challengeResponse) - 1, parsedChallenge));
    const auto acceptPacket = V12::buildConnectAccept(7, 9);
    V12::ConnectAccept parsedAccept;
    assert(V12::readConnectAccept(acceptPacket.data(), acceptPacket.size(), parsedAccept));
    assert(parsedAccept.serverSequence == 7 && parsedAccept.clientSequence == 9);
    {
        // TribesNext's native handshake bits: the challenge request after the cleared WON flag, and the proof
        // in the connect request (won/tribesnext_native.h).
        V12::NativeAuthChallenge native;
        const uint8_t nonceBytes[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
        const uint8_t ipBytes[4] = {108, 175, 245, 102};
        std::memcpy(native.nonce, nonceBytes, 8);
        std::memcpy(native.serverIp, ipBytes, 4);
        for (int i = 0; i < 600; ++i) native.blob.push_back((uint8_t)(i * 3 + 1));
        const auto request = V12::buildConnectChallengeRequest(51, 7, "", &native);
        assert(request[0] == V12::OobConnectChallengeRequest);
        V12BitStream requestStream(request.data() + 9, request.size() - 9);
        assert(requestStream.readHuffmanString().empty());
        assert(!requestStream.readFlag());
        assert(requestStream.readFlag());
        assert(requestStream.readU8() == 0x54);
        for (int i = 0; i < 8; ++i) assert(requestStream.readU8() == nonceBytes[i]);
        for (int i = 0; i < 4; ++i) assert(requestStream.readU8() == ipBytes[i]);
        assert(requestStream.readUnsigned(12) == 600);
        for (int i = 0; i < 600; ++i) assert(requestStream.readU8() == (uint8_t)(i * 3 + 1));
        assert(!requestStream.failed());
        assert(V12::buildConnectChallengeRequest(51, 7, "").size() < request.size());
        uint8_t proof[40];
        for (int i = 0; i < 40; ++i) proof[i] = (uint8_t)(200 - i);
        const auto connectRequest = V12::buildConnectRequest(1, 2, 51, false, {}, proof);
        V12BitStream connectStream(connectRequest.data() + 1, connectRequest.size() - 1);
        assert(connectStream.readU32() == 1 && connectStream.readU32() == 2 && connectStream.readU32() == 51);
        assert(connectStream.readFlag());
        for (int i = 0; i < 40; ++i) assert(connectStream.readU8() == proof[i]);
        assert(connectStream.readU32() == 0);
    }
    auto ping = V12::buildGameQuery(V12::OobGamePingRequest, 0, 0xabcdef01);
    assert(ping.size() == 6 && ping[0] == 14 && ping[2] == 0x01 && ping[5] == 0xab);
    auto pingResponse = V12::buildGamePingResponse(0, 0xabcdef01, "Torch Server");
    assert(pingResponse[0] == 16 && pingResponse.size() > 20);
    V12BitStream pingResponseStream(pingResponse.data() + 6,
                                    pingResponse.size() - 6);
    assert(pingResponseStream.readHuffmanString() == "VER5");
    assert(pingResponseStream.readU32() == V12::ProtocolVersion);
    assert(pingResponseStream.readU32() == V12::ProtocolVersion);
    assert(pingResponseStream.readU32() == 25034);
    assert(pingResponseStream.readHuffmanString() == "Torch Server");
    auto infoResponse = V12::buildGameInfoResponse(
        0, 0xabcdef01, "base", "Deathmatch", "riverdance", 0, 3, 32, 1);
    assert(infoResponse[0] == 20 && infoResponse.size() > 20);
    V12BitStream infoStream(infoResponse.data() + 6, infoResponse.size() - 6);
    assert(infoStream.readHuffmanString() == "base");
    assert(infoStream.readHuffmanString() == "Deathmatch");
    assert(infoStream.readHuffmanString() == "riverdance");
    assert(infoStream.readU8() == 0 && infoStream.readU8() == 3);
    assert(infoStream.readU8() == 32 && infoStream.readU8() == 1);
    auto disconnect = V12::buildDisconnectPacket(7, 9);
    assert(disconnect.size() >= 10 && disconnect[0] == V12::OobDisconnect);
    V12BitStream disconnectStream(disconnect.data() + 1, disconnect.size() - 1);
    assert(disconnectStream.readU32() == 7);
    assert(disconnectStream.readU32() == 9);
    assert(disconnectStream.readHuffmanString().empty());
    assert(!disconnectStream.failed());

    V12::PlayerGhostState fullState;
    fullState.position = {10, 20, 30};
    fullState.hasPosition = true;
    fullState.health = 42;
    fullState.hasHealth = true;
    fullState.energy = 77;
    fullState.hasEnergy = true;
    fullState.threads[0].sequence = 3;
    fullState.threads[0].valid = true;
    V12::PlayerGhostState sparseUpdate;
    sparseUpdate.position = {40, 50, 60};
    sparseUpdate.hasPosition = true;
    sparseUpdate.moving = true;
    sparseUpdate.hasMovement = true;
    const auto merged = V12::mergePlayerGhostState(fullState, sparseUpdate);
    assert(merged.position.x == 40 && merged.position.y == 50 && merged.position.z == 60);
    assert(merged.health == 42 && merged.energy == 77);
    assert(merged.moving && merged.threads[0].sequence == 3);

    V12::NetStringTable targetStrings;
    assert(targetStrings.set(7, "Alice"));
    V12BitWriter observerTargetWriter;
    observerTargetWriter.writeFlag(true); // one unguaranteed event
    observerTargetWriter.writeUnsigned(24, V12::EventClassBits); // TargetInfoEvent
    observerTargetWriter.writeUnsigned(9, 9);
    observerTargetWriter.writeFlag(true); observerTargetWriter.writeFlag(true); observerTargetWriter.writeUnsigned(7, 10);
    for (int i = 0; i < 4; ++i) observerTargetWriter.writeFlag(false); // skin, pref, voice, type
    observerTargetWriter.writeFlag(false); // sensor group
    observerTargetWriter.writeFlag(false); // datablock
    observerTargetWriter.writeFlag(false); // render flags
    observerTargetWriter.writeFlag(false); // voice pitch
    observerTargetWriter.writeFlag(false); // end unguaranteed events
    observerTargetWriter.writeFlag(false); // end guaranteed events
    std::vector<V12::ServerEvent> targetEvents;
    V12BitStream observerTargetStream(observerTargetWriter.data().data(), observerTargetWriter.data().size());
    assert(V12::readServerEvents(observerTargetStream, targetStrings, targetEvents));
    assert(targetEvents.size() == 1 && targetEvents[0].hasTargetInfo);
    assert(targetEvents[0].targetInfo.targetId == 9 &&
           targetEvents[0].targetInfo.hasName && targetEvents[0].targetInfo.name == "Alice");

    V12BitWriter missionWriter;
    missionWriter.writeFlag(true);
    missionWriter.writeUnsigned(13, V12::EventClassBits); // SetMissionCRCEvent
    missionWriter.writeUnsigned(0x78563412u, 32);
    missionWriter.writeFlag(false);
    missionWriter.writeFlag(false);
    V12BitStream missionStream(missionWriter.data().data(), missionWriter.data().size());
    std::vector<V12::ServerEvent> missionEvents;
    assert(V12::readServerEvents(missionStream, targetStrings, missionEvents));
    assert(missionEvents.size() == 1 && missionEvents[0].hasMissionCrc &&
           missionEvents[0].missionCrc == 0x78563412u);

    V12::ProtocolState protocolState(17);
    protocolState.noteSentDataPacket();
    protocolState.noteSentDataPacket();
    V12::DnetHeader receivedHeader;
    receivedHeader.connectSequenceBit = true;
    receivedHeader.sequence = 4;
    receivedHeader.highestAck = 1;
    receivedHeader.packetType = V12::PacketType::Data;
    assert(protocolState.processReceived(receivedHeader).accepted);
    const auto protocolSnapshot = protocolState.snapshot();
    protocolState.reset(99);
    protocolState.restore(protocolSnapshot);
    const auto restoredProtocol = protocolState.snapshot();
    assert(restoredProtocol.connectSequence == protocolSnapshot.connectSequence &&
           restoredProtocol.lastReceived == protocolSnapshot.lastReceived &&
           restoredProtocol.highestAcknowledged == protocolSnapshot.highestAcknowledged &&
           restoredProtocol.lastSent == protocolSnapshot.lastSent &&
           restoredProtocol.receiveAckMask == protocolSnapshot.receiveAckMask &&
           restoredProtocol.established == protocolSnapshot.established);

    V12::ProtocolState fixtureProtocolState(17);
    V12::ServerPacketOptions fixtureOptions;
    auto fixturePacket = fixtureProtocolState.buildServerPacket(fixtureOptions);
    V12BitStream fixtureStream(fixturePacket.data(), fixturePacket.size());
    V12::DnetHeader fixtureHeader;
    assert(V12::readDnetHeader(fixtureStream, fixtureHeader));
    V12::ProtocolState fixtureClientState(17);
    const auto fixtureResult = fixtureClientState.processReceived(fixtureHeader);
    assert(fixtureResult.accepted && fixtureResult.dispatchData);
    V12BitStream fixturePayload(fixturePacket.data(), fixturePacket.size(),
                                fixtureStream.position());
    std::vector<V12::ServerEvent> fixtureEvents;
    V12::ServerGameState fixtureGameState;
    V12Vec3 fixtureCompressionPoint;
    assert(V12::readServerPacketEvents(fixturePayload, targetStrings, fixtureEvents,
                                       &fixtureGameState, &fixtureCompressionPoint));
    assert(!V12::readServerPacketEvents(
        fixturePayload, targetStrings, fixtureEvents, nullptr, nullptr));

    V12::PlayerGhostState baseState;
    baseState.threads[0].sequence = 2;
    baseState.threads[0].valid = true;
    baseState.mountedImages[0].datablockId = 11;
    baseState.mountedImages[0].valid = true;
    V12::PlayerGhostState sparseState;
    sparseState.threads[0].forward = false;
    sparseState.threads[0].atEnd = true;
    sparseState.threads[0].valid = true;
    sparseState.mountedImages[0].datablockId = 17;
    sparseState.mountedImages[0].firing = true;
    sparseState.mountedImages[0].valid = true;
    const auto mergedState = V12::mergePlayerGhostState(baseState, sparseState);
    assert(!mergedState.threads[0].forward && mergedState.threads[0].atEnd);
    assert(mergedState.mountedImages[0].datablockId == 17 &&
           mergedState.mountedImages[0].firing);

    return 0;
}
