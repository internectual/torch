#include "sim/game_connection.h"
#include "ai/ai_connection.h"
#include "game/live_move.h"
#include "game/link_beam.h"
#include "game/observer_parity.h"
#include "sim/net_interface.h"
#include "core/timer.h"
#include "net/v12_protocol.h"
#include "net/v12_bitstream.h"
#include "net/torque_bit_writer.h"
#include <fcntl.h>
#include <functional>
#include "sim/net_string_table.h"
#include "sim/camera.h"
#include "sim/containers.h"
#include "sim/player.h"
#include "sim/projectiles.h"
#include "sim/client_targets.h"
#include "sim/nav_graph.h"
#include "sim/vehicle.h"
#include "sim/shape_collision_math.h"
#include "sim/datablock_pack.h"
#include "sim/path_manager.h"
#include "sim/ghost_priority.h"
#include "sim/force_field.h"
#include "sim/static_shapes.h"
#include "sim/shape_node_transform.h"
#include "sim/trigger.h"
#include "fs/file_system.h"
#include "fs/vl2_archive.h"
#include "render/dts_loader.h"
#include "sim/projectile_aim.h"
#include <map>
#include <set>
#include "sim/sim_state.h"
#include "game/demo.h"
#include "net/network.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "game/game.h"
#include "game/wind.h"
#include "game/terrain_register.h"
#include "render/dif_lighting_instance.h"
#include "render/gui_renderer.h"
#include "render/object_tree.h"
#include "render/commander_map.h"
#include "render/renderer.h"
#include "stb_image.h"
#include "stb_image_write.h"
#include "core/engine.h"
#include "core/console.h"

#include <cassert>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <thread>
#ifdef TORCH_HAVE_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
}

static void writeTinyAvi(const std::filesystem::path& path) {
    AVFormatContext* format=nullptr;
    assert(avformat_alloc_output_context2(&format,nullptr,"avi",path.string().c_str())>=0&&format);
    const AVCodec* encoder=avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    assert(encoder);
    AVStream* stream=avformat_new_stream(format,nullptr);
    AVCodecContext* codec=avcodec_alloc_context3(encoder);
    assert(stream&&codec);
    codec->codec_id=encoder->id;
    codec->codec_type=AVMEDIA_TYPE_VIDEO;
    codec->width=16;
    codec->height=16;
    codec->pix_fmt=AV_PIX_FMT_YUV420P;
    codec->time_base={1,10};
    codec->framerate={10,1};
    codec->gop_size=1;
    codec->max_b_frames=0;
    if (format->oformat->flags&AVFMT_GLOBALHEADER) codec->flags|=AV_CODEC_FLAG_GLOBAL_HEADER;
    assert(avcodec_open2(codec,encoder,nullptr)>=0);
    assert(avcodec_parameters_from_context(stream->codecpar,codec)>=0);
    stream->time_base=codec->time_base;
    if (!(format->oformat->flags&AVFMT_NOFILE)) assert(avio_open(&format->pb,path.string().c_str(),AVIO_FLAG_WRITE)>=0);
    assert(avformat_write_header(format,nullptr)>=0);
    AVFrame* frame=av_frame_alloc();
    AVPacket* packet=av_packet_alloc();
    assert(frame&&packet);
    frame->format=codec->pix_fmt;
    frame->width=codec->width;
    frame->height=codec->height;
    assert(av_frame_get_buffer(frame,32)>=0);
    auto drain=[&]() {
        while (avcodec_receive_packet(codec,packet)>=0) {
            av_packet_rescale_ts(packet,codec->time_base,stream->time_base);
            packet->stream_index=stream->index;
            assert(av_interleaved_write_frame(format,packet)>=0);
            av_packet_unref(packet);
        }
    };
    for (int frameIndex=0;frameIndex<4;++frameIndex) {
        assert(av_frame_make_writable(frame)>=0);
        for (int y=0;y<frame->height;++y)
            std::memset(frame->data[0]+y*frame->linesize[0],32+frameIndex*40,frame->width);
        for (int y=0;y<frame->height/2;++y) {
            std::memset(frame->data[1]+y*frame->linesize[1],96,frame->width/2);
            std::memset(frame->data[2]+y*frame->linesize[2],160,frame->width/2);
        }
        frame->pts=frameIndex;
        assert(avcodec_send_frame(codec,frame)>=0);
        drain();
    }
    assert(avcodec_send_frame(codec,nullptr)>=0);
    drain();
    assert(av_write_trailer(format)>=0);
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&codec);
    if (!(format->oformat->flags&AVFMT_NOFILE)) avio_closep(&format->pb);
    avformat_free_context(format);
}
#endif

static int createLoopbackListener(uint16_t& port) {
    const int listener=::socket(AF_INET,SOCK_STREAM,0);
    assert(listener>=0);
    int reuse=1;
    assert(::setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse))==0);
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    address.sin_port=0;
    assert(::bind(listener,(sockaddr*)&address,sizeof(address))==0);
    assert(::listen(listener,2)==0);
    socklen_t length=sizeof(address);
    assert(::getsockname(listener,(sockaddr*)&address,&length)==0);
    port=ntohs(address.sin_port);
    return listener;
}

class PhysicalZoneGrenadeProbe final : public GrenadeProjectileObject {
public:
    void setGravityMod(float value) { gravityMod = value; }
    void advance(Point3F& next) { computeNewState(next); }
};

class CorrectedAimProbe final : public ShapeBase {
public:
    using ShapeBase::getCorrectedAim;
};

class VehicleCollisionProbe final : public VehicleObject {
public:
    VehicleCollisionProbe() : VehicleObject("VehicleCollisionProbe") {}
    float tolerance() const { return collisionTolerance(); }
    void setHull(const std::vector<Point3F>& vertices,
                 const std::vector<std::pair<uint32_t,uint32_t>>& edges,
                 const std::vector<std::array<uint32_t,3>>& faces) {
        hull = &vertices;
        hullEdges = &edges;
        hullFaces = &faces;
    }
    bool collideAndReport(const TorqueMath::Matrix& transform) {
        std::vector<Contact> contacts;
        collide(transform,tolerance(),&contacts);
        return !contacts.empty();
    }
    float closestDistance(const TorqueMath::Matrix& transform) {
        return collide(transform,tolerance(),nullptr);
    }
    void setSteeringForNullMove(float value) { steering[0]=value; }
    float steeringForNullMove() const { return steering[0]; }
    void applyMoveForNullMove(const ClientMoveIn* move) { updateMove(move); }
    float normalContactMomentum(float dt,float normalVelocity=0.0f) {
        Rigid::State trial{};
        trial.linVelocity.z=normalVelocity;
        const Contact contact{{0,0,0},{0,0,1},0.0f,{}};
        resolveContacts(trial,{contact},dt);
        return trial.linMomentum.z;
    }
    bool contactsHaveNonnegativeDistances(const TorqueMath::Matrix& transform) {
        std::vector<Contact> contacts;
        collide(transform,tolerance(),&contacts);
        return std::all_of(contacts.begin(),contacts.end(),
                           [](const Contact& contact) { return contact.distance >= 0.0f; });
    }
    bool sweptCollideAndReport(const TorqueMath::Matrix& transform,const TorqueMath::Matrix& from) {
        std::vector<Contact> contacts;
        collide(transform,tolerance(),&contacts,&from);
        return !contacts.empty();
    }
    Point3F firstContactNormal(const TorqueMath::Matrix& transform) {
        std::vector<Contact> contacts;
        collide(transform,tolerance(),&contacts);
        return contacts.empty()?Point3F{}:contacts.front().normal;
    }
};

class HoverCollisionMaskProbe final : public HoverVehicleObject {
public:
    uint32_t mask() const { return collisionMask(); }
};

class FlyingCollisionMaskProbe final : public FlyingVehicleObject {
public:
    uint32_t mask() const { return collisionMask(); }
};

class WheeledCollisionMaskProbe final : public WheeledVehicleObject {
public:
    uint32_t mask() const { return collisionMask(); }
};

class WheeledVehiclePhysicsProbe final : public WheeledVehicleObject {
public:
    void setAngularState(const Point3F& velocity,const Point3F& momentum) {
        rigid.state.angVelocity=velocity;
        rigid.state.angMomentum=momentum;
    }
    void setRigidTransformForProbe(const TorqueMath::Matrix& transform) {
        rigid.state.setTransform(transform);
    }
    void updateForcesForProbe() { updateForces(); }
    Point3F torqueForProbe() const { return rigid.state.torque; }
    Point3F massCenterForProbe() const { return rigid.centerOfMass; }
};

class HoverVehiclePhysicsProbe final : public HoverVehicleObject {
public:
    void setAngularState(const Point3F& velocity,const Point3F& momentum) {
        rigid.state.angVelocity=velocity;
        rigid.state.angMomentum=momentum;
    }
    void setRollControl(float speed,float steeringInput) {
        rigid.state.linVelocity={speed,0,0};
        steering[0]=steeringInput;
        steering[1]=0;
    }
    void updateForcesForProbe() { updateForces(); }
    Point3F torqueForProbe() const { return rigid.state.torque; }
};

class FlyingVehiclePhysicsProbe final : public FlyingVehicleObject {
public:
    void setRollControl(float speed,float steeringInput) {
        rigid.state.linVelocity={speed,0,0};
        rigid.state.angMomentum={0,0,0};
        steering[0]=steeringInput;
        steering[1]=0;
    }
    void setAngularState(const Point3F& velocity,const Point3F& momentum) {
        rigid.state.angVelocity=velocity;
        rigid.state.angMomentum=momentum;
    }
    void updateForcesForProbe() { updateForces(); }
    Point3F torqueForProbe() const { return rigid.state.torque; }
};

int main() {
    setenv("ALSOFT_DRIVERS", "null", 1);
    const char* data = std::getenv("TORCH_TEST_DATA");
    const char* home = std::getenv("HOME");
    const auto dataRoot = data && *data ? std::filesystem::path(data)
        : home && *home ? std::filesystem::path(home) / ".torch" : std::filesystem::path{};
    const auto base = dataRoot / "base";
    const auto scriptsPath = base / "scripts.vl2";
    const auto shapesPath = base / "shapes.vl2";
    if (dataRoot.empty() || !std::filesystem::is_regular_file(scriptsPath) ||
        !std::filesystem::is_regular_file(shapesPath)) {
        std::puts("network_loopback_test: set TORCH_TEST_DATA to an extracted Tribes 2 installation with scripts.vl2 and shapes.vl2");
        return 77;
    }
    auto scratchTemplate = (std::filesystem::temp_directory_path() / "torch-loopback.XXXXXX").string();
    assert(mkdtemp(scratchTemplate.data()));
    const struct ScratchDirectory {
        std::filesystem::path path;
        ~ScratchDirectory() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } scratch{scratchTemplate};
    {
        MatrixF dts;
        dts.identity();
        dts.m[0][0]=0; dts.m[0][1]=-1;
        dts.m[1][0]=1; dts.m[1][1]=0;
        dts.setTranslation({1,2,3});
        const TorqueMath::Matrix node=ShapeNodeTransform::toTorque(dts);
        assert(node[3]==1&&node[7]==3&&node[11]==2);
        const float input[3]={1,0,0};
        float point[3];
        TorqueMath::mulP(node,input,point);
        assert(point[0]==1&&point[1]==3&&point[2]==3);
        const auto identity=TorqueMath::mul(node,ShapeNodeTransform::inverseRigid(node));
        for (int row=0;row<4;++row) for (int column=0;column<4;++column)
            assert(std::fabs(identity[(size_t)row*4+column]-(row==column?1.0f:0.0f))<1e-5f);
    }
    {
        TorqueScript variables;
        variables.setGlobal("$pref::CheckboxSyncProbe", VMValue(0));
        variables.setGlobal("$Pref::CheckboxSyncProbe", VMValue(1));
        assert(variables.getGlobal("$pref::CheckboxSyncProbe").toInt() == 1);
        assert(Console::instance().find("$pref::CheckboxSyncProbe") != nullptr);
        assert(Console::instance().find("$Pref::CheckboxSyncProbe") == nullptr);
    }
    {
        const auto forward = LiveMovePolicy::makeMove({.forward = true, .right = true,
                                                       .jump = true, .up = true, .fire = true});
        assert(forward.x == 32 && forward.y == 32 && forward.z == 32);
        assert(forward.trigger[0] && !forward.trigger[1] && forward.trigger[2]);
        const auto backward = LiveMovePolicy::makeMove({.backward = true, .left = true,
                                                        .jet = true, .down = true, .freeLook = true});
        assert(backward.x == 0 && backward.y == 0 && backward.z == 0);
        assert(!backward.trigger[0] && !backward.trigger[1] && backward.trigger[3] &&
               backward.freeLook);
        // Jump and jet are triggers; only moveup/movedown move along z.
        const auto triggersOnly = LiveMovePolicy::makeMove({.jump = true, .jet = true});
        assert(triggersOnly.z == 16);
        const auto neutral = LiveMovePolicy::makeMove({});
        assert(neutral.x == 16 && neutral.y == 16 && neutral.z == 16);
        float accumulatedPitch = 0.0f, accumulatedYaw = 0.0f;
        LiveMovePolicy::accumulateLook(accumulatedPitch, accumulatedYaw, 0.1f, -0.2f);
        LiveMovePolicy::accumulateLook(accumulatedPitch, accumulatedYaw, 0.2f, 0.3f);
        const auto look = LiveMovePolicy::makeMove({.yaw = accumulatedYaw,
                                                    .pitch = accumulatedPitch});
        assert(look.yaw == 1043 && look.pitch == 3129);
        assert(look.x == 16 && look.y == 16);
        const auto leftLook = LiveMovePolicy::makeMove({.yaw = -1.0f});
        assert(LiveMovePolicy::angleRadians(leftLook.yaw) < 0.0f);
        assert(LiveMovePolicy::yawDeltaFromMouseX(10.0f) > 0.0f);
        // (liveClient, mapperMode, connected)
        static_assert(LiveMovePolicy::shouldAllowCameraCommand(false, false, false));
        static_assert(LiveMovePolicy::shouldAllowCameraCommand(false, true, false));
        static_assert(LiveMovePolicy::shouldAllowCameraCommand(false, true, true));
        static_assert(!LiveMovePolicy::shouldAllowCameraCommand(false, false, true));
        static_assert(!LiveMovePolicy::shouldAllowCameraCommand(true, false, true));
        static_assert(!LiveMovePolicy::shouldAllowCameraCommand(true, true, false));
        assert(LiveMovePolicy::yawDeltaFromMouseX(-10.0f) < 0.0f);
        const auto invalidAngles = LiveMovePolicy::makeMove({
            .yaw = std::numeric_limits<float>::infinity(),
            .pitch = std::numeric_limits<float>::quiet_NaN()});
        assert(invalidAngles.yaw == 0 && invalidAngles.pitch == 0);
        assert(LiveMovePolicy::shouldCaptureMouse(true, false, false));
        assert(!LiveMovePolicy::shouldCaptureMouse(true, false, true));
        assert(!LiveMovePolicy::shouldCaptureMouse(true, true, false));
        assert(!LiveMovePolicy::shouldCaptureMouse(false, false, false));
        assert(LiveMovePolicy::shouldToggleLocalFreeCamera(false));
        assert(!LiveMovePolicy::shouldToggleLocalFreeCamera(true));
        assert(LiveMovePolicy::shouldResumeLiveGameForContent("PlayGui", true, true));
        assert(!LiveMovePolicy::shouldResumeLiveGameForContent("PlayGui", true, false));
        assert(!LiveMovePolicy::shouldResumeLiveGameForContent("LobbyGui", true, true));
        assert(LiveMovePolicy::shouldAdvanceLivePlaybackInShell(true, true, true));
        assert(!LiveMovePolicy::shouldAdvanceLivePlaybackInShell(false, true, true));
        assert(!LiveMovePolicy::shouldAdvanceLivePlaybackInShell(true, false, true));
        assert(!LiveMovePolicy::shouldAdvanceLivePlaybackInShell(true, true, false));
        assert(LiveMovePolicy::shouldMutateLocalWeaponState(false));
        assert(!LiveMovePolicy::shouldMutateLocalWeaponState(true));
        assert(ObserverParity::shouldCycleReplayTargets(true, false));
        assert(!ObserverParity::shouldCycleReplayTargets(true, true));
        assert(ObserverParity::shouldCycleLiveTargets(true, true, true));
        assert(!ObserverParity::shouldCycleLiveTargets(true, false, false));
        assert(!ObserverParity::shouldCycleLiveTargets(false, true, true));
        constexpr float bodyYaw = 0.7f, headYaw = -0.2f, headPitch = 0.15f;
        const auto playerAim = playerAimDirection(bodyYaw, headYaw, headPitch, 0.8f);
        const auto cameraAim = T2Demo::cameraDirectionFromYawPitch(
            bodyYaw + headYaw * 0.8f, headPitch * 0.8f);
        assert(std::fabs(playerAim.x - cameraAim.x) < 1e-6f);
        assert(std::fabs(playerAim.y - cameraAim.y) < 1e-6f);
        assert(std::fabs(playerAim.z - cameraAim.z) < 1e-6f);
    }
    {
        GhostPriority::Scope scope;
        scope.position = {0, 0, 0};
        scope.forward = {0, 1, 0};
        scope.visibleDistance = 100.0f;
        scope.cosFov = 0.7071f;
        const GhostPriority::Interest ordinary{};
        const float inFront = GhostPriority::score({0, 10, 0}, {}, scope, ordinary, 0);
        const float behind = GhostPriority::score({0, -10, 0}, {}, scope, ordinary, 0);
        assert(inFront > behind);
        assert(GhostPriority::score({0, 10, 0}, {}, scope, ordinary, 5) == inFront + 0.5f);
        assert(GhostPriority::score({0, 10, 0}, {}, scope, ordinary, 5, false) == 0.5f);
        GhostPriority::Interest player;
        player.player = true;
        assert(GhostPriority::score({0, 10, 0}, {}, scope, player, 0) == inFront + 0.15f);
        GhostPriority::Interest ownedProjectile;
        ownedProjectile.projectile = true;
        ownedProjectile.ownedProjectile = true;
        assert(GhostPriority::score({0, 10, 0}, {0, -10, 0}, scope, ownedProjectile, 0) > inFront + 0.29f);
    }
    ScriptEngine providerEngine;
    assert(providerEngine.init());
    {
        GameConnection sender;
        sender.curRate.updateDelay = 1;
        sender.curRate.packetSize = 450;
        std::vector<std::vector<uint8_t>> packets;
        sender.deliver = [&](const std::vector<uint8_t>& packet) { packets.push_back(packet); };
        V12::ProtocolState peer(sender.getConnectSequence());
        auto headerOf = [](const std::vector<uint8_t>& packet) {
            V12BitStream stream(packet.data(), packet.size());
            V12::DnetHeader header;
            assert(V12::readDnetHeader(stream, header));
            return header;
        };
        for (int i = 0; i < 30; ++i) sender.checkPacketSend(i * 0.002);
        assert(packets.size() == 30 && sender.moves.empty());
        for (const auto& packet : packets)
            assert(peer.processReceived(headerOf(packet)).accepted);
        assert(!peer.windowFull());

        sender.checkPacketSend(0.1);
        assert(packets.size() == 31);
        const auto acknowledgement = headerOf(packets.back());
        assert(acknowledgement.packetType == V12::PacketType::Ack);
        assert(peer.processReceived(acknowledgement).accepted);
        const auto peerAck = peer.buildPacket(V12::PacketType::Ack);
        sender.receivePacket(peerAck.data(), peerAck.size());
        const size_t beforeResume = packets.size();
        sender.checkPacketSend(0.2);
        assert(packets.size() == beforeResume + 1);
        assert(headerOf(packets.back()).packetType == V12::PacketType::Data);
    }
    {
        AudioSystem audio;
        assert(audio.init());
        auto* stream = audio.createPcmStream(1.0f, 20);
        assert(stream);
        std::array<int16_t, 160> frame{};
        for (int i = 0; i < (int)frame.size(); ++i)
            frame[i] = static_cast<int16_t>(std::sin(i * 0.1f) * 6000.0f);
        assert(audio.queuePcm16(stream, frame.data(), frame.size()));
        audio.pauseAll();
        assert(stream->paused);
        assert(audio.queuePcm16(stream, frame.data(), frame.size()));
        audio.updateStreams();
        assert(stream->paused);
        audio.resumeAll();
        audio.finishPcmStream(stream);
        for (int i = 0; i < 1000 && !audio.pcmStreamDrained(stream); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(audio.pcmStreamDrained(stream));
        audio.releasePcmStream(stream);
        assert(!audio.isSourceAlive(stream));

        auto* cancelled = audio.createPcmStream(1.0f, 20);
        assert(cancelled && audio.queuePcm16(cancelled, frame.data(), frame.size()));
        audio.releasePcmStream(cancelled);
        audio.shutdown();
    }
    {
        GameConnection listener;
        listener.maxVoiceChannels = 1;
        listener.wouldListenTo[1] = false;
        assert(!listener.startListening(1));
        assert(listener.curVoiceChannels == 0 && !listener.listeningTo[1]);
    }
    auto* testFileSystem = new FileSystem;
    assert(testFileSystem->init({dataRoot.string()}));
    Vl2Archive scriptsArchive;
    assert(scriptsArchive.open(scriptsPath.c_str()));
    std::vector<uint8_t> gameGuiData;
    assert(scriptsArchive.readFile("gui/GameGui.gui", gameGuiData) && !gameGuiData.empty());
    Engine::instance().filesys = testFileSystem;
    Engine::instance().scr = &providerEngine;
    TorqueScript* utilityScript = providerEngine.ts();
    const auto repaintNative=utilityScript->getNatives().find("guicanvas::repaint");
    assert(repaintNative!=utilityScript->getNatives().end());
    assert(repaintNative->second({VMValue("Canvas")}).toString().empty());
    {
        GuiRenderer inspectorGui;
        GuiRenderer* previousGui=Engine::instance().gui;
        Engine::instance().gui=&inspectorGui;
        auto* object=new ScriptObject;
        object->name="InspectorTypedProbe";
        object->className="SimObject";
        object->fields["integerField"]=VMValue(3);
        object->fields["floatField"]=VMValue(1.25f);
        object->fields["stringField"]=VMValue("before");
        providerEngine.addObject(object);
        utilityScript->execute("new GuiControl(InspectorTypedControlProbe) {};");
        auto* inspectorObject=providerEngine.findObject("InspectorTypedControlProbe");
        auto* inspector=inspectorObject?inspectorGui.soToGui(inspectorObject->name,nullptr):nullptr;
        assert(inspectorObject&&inspector);
        inspector->className="GuiInspector";
        assert(utilityScript->getNatives().at("guiinspector::inspect")(
            {VMValue(inspectorObject->name),VMValue(object->name)}).toString().empty());
        // A row per field: its value in the InspectStatic<field> control.
        inspectorGui.refresh();
        for (const auto& [field, value] : {std::pair<const char*, const char*>{"integerField", "9"},
                                          {"floatField", "2.5"}, {"stringField", "after"}}) {
            GuiControl* edit = inspectorGui.findControl(std::string("InspectStatic") + field);
            assert(edit);
            edit->text = value;
        }
        // inspector.apply(newName): retail requires the name argument.
        assert(utilityScript->getNatives().at("guiinspector::apply")(
            {VMValue(inspectorObject->name),VMValue(object->name)}).toString().empty());
        assert(object->fields["integerField"].type==VMValue::Int&&object->fields["integerField"].toInt()==9);
        assert(object->fields["floatField"].type==VMValue::Float&&object->fields["floatField"].toFloat()==2.5f);
        assert(object->fields["stringField"].type==VMValue::String&&object->fields["stringField"].toString()=="after");
        assert(inspectorGui.removeControl(inspectorObject->name));
        assert(providerEngine.deleteScriptObject(inspectorObject->name));
        assert(providerEngine.deleteScriptObject(object->name));
        Engine::instance().gui=previousGui;
    }
    {
        utilityScript->execute("new SimpleNetObject(SimpleMessageProbe) { message = \"initial\"; };");
        auto* object=providerEngine.findObject("SimpleMessageProbe");
        auto* networkObject=object?dynamic_cast<NetObject*>(object->engine.get()):nullptr;
        assert(networkObject&&std::string(networkObject->netClassName())=="SimpleNetObject");
        GameConnection connection;
        TorqueBitWriter initial;
        networkObject->packUpdate(connection,1u,initial);
        V12BitStream initialStream(initial.data().data(),initial.data().size());
        assert(initialStream.readHuffmanString()=="initial");
        assert(utilityScript->callObjectMethod(object->name,"setMessage",{VMValue("updated")}));
        assert(object->fields["message"].toString()=="updated");
        TorqueBitWriter update;
        networkObject->packUpdate(connection,1u<<1,update);
        V12BitStream updateStream(update.data().data(),update.data().size());
        assert(updateStream.readHuffmanString()=="updated");
        assert(providerEngine.deleteScriptObject(object->name));
    }
    if (Engine::instance().hasGame()) {
        World::WorldObject positionProbe;
        positionProbe.className="StaticShape";
        positionProbe.objectName="NativePositionProbe";
        positionProbe.pos={12,13,14};
        auto& world=Engine::instance().game().world();
        world.addObject(positionProbe);
        const auto& natives=utilityScript->getNatives();
        auto getPosition=natives.find("getposition");
        assert(getPosition!=natives.end());
        assert(getPosition->second({VMValue("NativePositionProbe")}).toString()=="12 13 14");
        assert(world.deleteMissionObject("NativePositionProbe"));
        auto chase=natives.find("gameconnection::chasecam");
        assert(chase!=natives.end());
        assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==1);
        assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==0);
        assert(chase->second({VMValue("ServerConnection"),VMValue(0)}).toInt()==0);
        assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==1);
        assert(chase->second({VMValue("ServerConnection"),VMValue(0)}).toInt()==0);
    }
    {
        utilityScript->execute("new ShapeBase(ShapeBaseNativeProbe) {};");
        ScriptObject* object=providerEngine.findObject("ShapeBaseNativeProbe");
        assert(object&&dynamic_cast<ShapeBase*>(object->engine.get()));
        const auto& natives=utilityScript->getNatives();
        assert(natives.at("setvelocity")({VMValue(object->name),VMValue("3 4 5")}).toInt()==1);
        assert(natives.at("getvelocity")({VMValue(object->name)}).toString()=="3 4 5");
        VMValue methodResult;
        assert(utilityScript->callObjectMethod(object->name,"setVelocity",{VMValue("6 7 8")}));
        assert(utilityScript->callObjectMethod(object->name,"getVelocity",{},&methodResult));
        assert(methodResult.toString()=="3 4 5");
        assert(natives.at("setscale")({VMValue(object->name),VMValue("2 3 4")}).toInt()==1);
        assert(natives.at("getscale")({VMValue(object->name)}).toString()=="2 3 4");
        assert(utilityScript->callObjectMethod(object->name,"getDamageState",{},&methodResult));
        assert(methodResult.toString()=="Enabled");
        assert(utilityScript->callObjectMethod(object->name,"setDamageState",{VMValue("Disabled")}));
        assert(utilityScript->callObjectMethod(object->name,"isDisabled",{},&methodResult));
        assert(methodResult.toInt()==1);
        assert(utilityScript->callObjectMethod(object->name,"setCloaked",{VMValue(1)}));
        assert(utilityScript->callObjectMethod(object->name,"isCloaked",{},&methodResult));
        assert(methodResult.toInt()==1);
        assert((dynamic_cast<ShapeBase*>(object->engine.get())->pendingMask & ShapeBase::CloakMask) != 0);
        auto* shape = dynamic_cast<ShapeBase*>(object->engine.get());
        shape->pendingMask = 0;
        utilityScript->execute("ShapeBaseNativeProbe.setInvincibleMode(5, 2);");
        assert(shape->invincibleTime == 5.0f && shape->invincibleSpeed == 2.0f);
        assert(shape->pendingMask & ShapeBase::InvincibleMask);
        assert(providerEngine.deleteScriptObject(object->name));
    }
    {
        ScriptObject* ai=providerEngine.createEngineObject("AIConnection","AINativeProbe");
        ScriptObject* task=providerEngine.createEngineObject("AITask","AITaskNativeProbe");
        assert(ai&&task);
        assert(utilityScript->callObjectMethod(ai->name,"setSkillLevel",{VMValue(0.75)}));
        VMValue result;
        assert(utilityScript->callObjectMethod(ai->name,"getSkillLevel",{},&result));
        assert(std::fabs(result.toFloat()-0.75f)<1e-6f);
        assert(utilityScript->callObjectMethod(ai->name,"setDetectPeriod",{VMValue(240)}));
        assert(utilityScript->callObjectMethod(ai->name,"getDetectPeriod",{},&result));
        assert(result.toInt()==240);
        assert(utilityScript->callObjectMethod(ai->name,"setDangerLocation",{VMValue("1 2 3"),VMValue(4)}));
        assert(utilityScript->callObjectMethod(task->name,"setWeight",{VMValue(18)}));
        assert(utilityScript->callObjectMethod(task->name,"getWeight",{},&result));
        assert(result.toInt()==18);
        assert(utilityScript->callObjectMethod(task->name,"setWeightFreq",{VMValue(2)}));
        assert(utilityScript->callObjectMethod(task->name,"setMonitorFreq",{VMValue(7)}));
        assert(utilityScript->callObjectMethod(task->name,"reWeight",{}));
        assert(utilityScript->callObjectMethod(task->name,"reMonitor",{}));
        assert(providerEngine.deleteScriptObject(task->name));
        assert(providerEngine.deleteScriptObject(ai->name));
    }
    {
        utilityScript->execute(
            "new AIObjectiveQ(AIObjectiveQueueProbe) {};"
            "new AIObjective(AIObjectiveLowProbe) { weightLevel1 = \"2\"; };"
            "new AIObjective(AIObjectiveHighProbe) { weightLevel1 = \"9\"; };"
            "AIObjectiveQueueProbe.add(AIObjectiveLowProbe);"
            "AIObjectiveQueueProbe.add(AIObjectiveHighProbe);");
        auto* queue=providerEngine.findObject("AIObjectiveQueueProbe");
        auto* high=providerEngine.findObject("AIObjectiveHighProbe");
        assert(queue&&high);
        assert(utilityScript->callObjectMethod(queue->name,"sortByWeight",{}));
        assert(queue->internals["__child0"].toString()==std::to_string(providerEngine.objectId(high)));
        for (const char* name:{"AIObjectiveQueueProbe","AIObjectiveLowProbe","AIObjectiveHighProbe"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        GuiRenderer gui;
        GuiRenderer* previousGui=Engine::instance().gui;
        Engine::instance().gui=&gui;
        utilityScript->execute("new GuiTreeViewCtrl(TreeNativeProbe) {};");
        auto* object=providerEngine.findObject("TreeNativeProbe");
        assert(object);
        VMValue result;
        assert(utilityScript->callObjectMethod(object->name,"insertItem",
                                               {VMValue(0),VMValue("Root"),VMValue("root-data"),
                                                VMValue(4),VMValue(5)},&result));
        const int itemId=result.toInt();
        assert(itemId>0);
        auto* tree=Engine::instance().guiRenderer().findControl(object->name);
        assert(tree&&tree->treeItems.size()==1);
        // Retail ignores the image arguments (images 0 and 1).
        assert(tree->treeItems[0].icon.empty()&&tree->treeItems[0].normalImage==0&&
               tree->treeItems[0].expandedImage==1);
        assert(utilityScript->callObjectMethod(object->name,"getItemCount",{},&result));
        assert(result.toInt()==1);
        assert(utilityScript->callObjectMethod(object->name,"getFirstRootItem",{},&result));
        assert(result.toInt()==itemId);
        assert(utilityScript->callObjectMethod(object->name,"editItem",
                                               {VMValue(itemId),VMValue("Changed")},&result));
        assert(result.toInt()==0&&tree->treeItems[0].text=="Root"&&tree->treeItems[0].data=="root-data");
        assert(utilityScript->callObjectMethod(object->name,"editItem",
                                               {VMValue(itemId),VMValue("Changed"),VMValue("new-data")},&result));
        assert(result.toInt()==1&&tree->treeItems[0].text=="Changed"&&tree->treeItems[0].data=="new-data");
        assert(utilityScript->callObjectMethod(object->name,"getItemText",{VMValue(itemId)},&result));
        assert(result.toString()=="Changed");
        assert(utilityScript->callObjectMethod(object->name,"getItemValue",{VMValue(itemId)},&result));
        assert(result.toString()=="new-data");
        assert(utilityScript->callObjectMethod(object->name,"selectItem",{VMValue(itemId)},&result));
        assert(result.toInt()==1);
        assert(tree&&tree->selectedTreeItem==itemId);
        assert(utilityScript->callObjectMethod(object->name,"getSelectedItem",{},&result));
        assert(result.toInt()==itemId);
        assert(utilityScript->callObjectMethod(object->name,"selectItem",
                                                {VMValue(itemId),VMValue(0)},&result));
        assert(result.toInt()==1&&tree->selectedTreeItem==0);
        assert(utilityScript->callObjectMethod(object->name,"getSelectedItem",{},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(object->name,"selectItem",
                                               {VMValue(itemId),VMValue(1)},&result));
        assert(result.toInt()==1&&tree->selectedTreeItem==itemId);
        assert(utilityScript->callObjectMethod(object->name,"selectItem",
                                               {VMValue(999),VMValue(1)},&result));
        assert(result.toInt()==0&&tree->selectedTreeItem==itemId);
        assert(utilityScript->callObjectMethod(object->name,"expandItem",{VMValue(itemId)},&result));
        assert(result.toInt()==1);
        assert(tree&&tree->treeItems.size()==1&&tree->treeItems[0].expanded);
        assert(utilityScript->callObjectMethod(object->name,"expandItem",
                                               {VMValue(itemId),VMValue(0)},&result));
        assert(result.toInt()==1&&!tree->treeItems[0].expanded);
        assert(utilityScript->callObjectMethod(object->name,"expandItem",
                                               {VMValue(itemId),VMValue(1)},&result));
        assert(result.toInt()==1&&tree->treeItems[0].expanded);
        assert(utilityScript->callObjectMethod(object->name,"insertItem",
                                                {VMValue(itemId),VMValue("Child"),VMValue("child-data")},&result));
        const int childId=result.toInt();
        assert(childId>0&&tree->treeItems.size()==2);
        assert(utilityScript->callObjectMethod(object->name,"insertItem",
                                                {VMValue(itemId),VMValue("Sibling"),VMValue("sibling-data")},&result));
        const int siblingId=result.toInt();
        assert(siblingId>childId);
        assert(utilityScript->callObjectMethod(object->name,"getChild",{VMValue(itemId)},&result));
        assert(result.toInt()==childId);
        assert(utilityScript->callObjectMethod(object->name,"getParent",{VMValue(childId)},&result));
        assert(result.toInt()==itemId);
        assert(utilityScript->callObjectMethod(object->name,"getNextSibling",{VMValue(childId)},&result));
        assert(result.toInt()==siblingId);
        assert(utilityScript->callObjectMethod(object->name,"getPrevSibling",{VMValue(siblingId)},&result));
        assert(result.toInt()==childId);
        assert(utilityScript->callObjectMethod(object->name,"moveItemUp",{VMValue(siblingId)}));
        assert(utilityScript->callObjectMethod(object->name,"getChild",{VMValue(itemId)},&result));
        assert(result.toInt()==siblingId);
        assert(tree->selectedTreeItem==itemId);
        assert(utilityScript->callObjectMethod(object->name,"getNextSibling",{VMValue(siblingId)},&result));
        assert(result.toInt()==childId);
        assert(utilityScript->callObjectMethod(object->name,"getObject",{VMValue(itemId)},&result));
        assert(result.toInt()==siblingId);
        assert(utilityScript->callObjectMethod(object->name,"selectItem",{VMValue(childId)}));
        assert(tree->selectedTreeItem==childId);
        assert(utilityScript->callObjectMethod(object->name,"selectItem",
                                               {VMValue(childId),VMValue(0)}));
        assert(tree->selectedTreeItem==0);
        assert(utilityScript->callObjectMethod(object->name,"selectItem",{VMValue(childId)}));
        assert(tree->selectedTreeItem==childId);
        assert(utilityScript->callObjectMethod(object->name,"getSelectedItem",{},&result));
        assert(result.toInt()==childId);
        assert(utilityScript->callObjectMethod(object->name,"removeItem",{VMValue(itemId)},&result));
        assert(result.toInt()==1&&tree->treeItems.empty()&&tree->selectedTreeItem==0);
        assert(utilityScript->callObjectMethod(object->name,"removeItem",{VMValue(itemId)},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(object->name,"insertItem",
                                                {VMValue(0),VMValue("NoValue")},&result));
        assert(result.toInt()==itemId&&tree->treeItems.size()==1&&tree->treeItems[0].data.empty());
        assert(utilityScript->callObjectMethod(object->name,"insertItem",
                                                {VMValue(999),VMValue("Invalid"),VMValue("")},&result));
        assert(result.toInt()==0&&tree->treeItems.size()==1);
        assert(utilityScript->callObjectMethod(object->name,"removeItem",{VMValue(0)},&result));
        assert(result.toInt()==1&&tree->treeItems.empty());
        assert(utilityScript->callObjectMethod(object->name,"clear",{}));
        assert(tree->treeItems.empty());
        assert(tree->selectedTreeItem==0&&tree->nextTreeItemId==1);
        assert(utilityScript->callObjectMethod(object->name,"insertItem",
                                               {VMValue(0),VMValue("Reused ID")},&result));
        assert(result.toInt()==1);
        assert(utilityScript->callObjectMethod(object->name,"clear",{}));
        utilityScript->execute("new GuiTreeView(TreeOpenProbe) {};"
                               "new SimSet(TreeOpenRoot) {}; new SimSet(TreeOpenGroup) {};"
                               "new SimObject(TreeOpenLeaf) {};"
                               "TreeOpenRoot.add(TreeOpenGroup); TreeOpenRoot.add(TreeOpenLeaf);"
                               "TreeOpenGroup.add(TreeOpenLeaf);");
        assert(utilityScript->callObjectMethod("TreeOpenProbe","open",{VMValue("TreeOpenRoot")}));
        // GuiTreeView shows the opened set's hierarchy from the objects
        // themselves; the selection is the objects' selected flag.
        auto* openTree=Engine::instance().guiRenderer().findControl("TreeOpenProbe");
        assert(openTree&&ObjectTree::isObjectTree(*openTree));
        assert(GuiShared::field(*openTree,"treeRoot")==
               std::to_string(providerEngine.objectId(providerEngine.findObject("TreeOpenRoot"))));
        assert(utilityScript->callObjectMethod("TreeOpenProbe","isSelectionEmpty",{},&result));
        assert(result.toInt()==1);
        utilityScript->execute("TreeOpenLeaf.selected = 1;");
        assert(utilityScript->callObjectMethod("TreeOpenProbe","isSelectionEmpty",{},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod("TreeOpenProbe","deleteSelection",{}));
        assert(!providerEngine.findObject("TreeOpenLeaf"));
        utilityScript->execute("new SimObject(TreeOpenLeaf) {};");
        assert(providerEngine.deleteScriptObject("TreeOpenProbe"));
        assert(providerEngine.deleteScriptObject("TreeOpenRoot"));
        assert(providerEngine.deleteScriptObject("TreeOpenGroup"));
        assert(providerEngine.deleteScriptObject("TreeOpenLeaf"));
        utilityScript->execute("new GuiCanvas(CanvasNativeProbe) {};");
        auto* canvas=providerEngine.findObject("CanvasNativeProbe");
        assert(canvas);
        gui.dialogStackForDebug().push_back(tree);
        assert(gui.dialogStackForDebug().size()==1);
        const auto& canvasNatives=utilityScript->getNatives();
        assert(canvasNatives.count("getcontent"));
        assert(canvasNatives.at("getcontent")({}).toInt()==providerEngine.objectId(object));
        assert(utilityScript->callObjectMethod(canvas->name,"reset",{}));
        assert(gui.dialogStackForDebug().size()==1&&gui.dialogStackForDebug().front()==tree);
        gui.dialogStackForDebug().clear();
        assert(utilityScript->callObjectMethod(canvas->name,"cursorOff",{},&result));
        assert(!gui.isCursorOn());
        assert(utilityScript->callObjectMethod(canvas->name,"isCursorOn",{},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(canvas->name,"cursorOn",{},&result));
        assert(gui.isCursorOn());
        utilityScript->execute("new GuiCursor(CanvasCursorProbe) {}; new GuiControl(CanvasInvalidCursorProbe) {};");
        auto* cursorObject=providerEngine.findObject("CanvasCursorProbe");
        auto* invalidCursorObject=providerEngine.findObject("CanvasInvalidCursorProbe");
        assert(cursorObject&&invalidCursorObject);
        assert(utilityScript->callObjectMethod(canvas->name,"setCursor",{VMValue(cursorObject->name)}));
        assert(gui.defaultCursor()==providerEngine.objectKey(cursorObject));
        assert(utilityScript->callObjectMethod(canvas->name,"setCursor",{VMValue(invalidCursorObject->name)}));
        assert(gui.defaultCursor()==providerEngine.objectKey(cursorObject));
        assert(utilityScript->callObjectMethod(canvas->name,"setCursor",{VMValue("")}));
        assert(gui.defaultCursor().empty());
        assert(providerEngine.deleteScriptObject(cursorObject->name));
        assert(providerEngine.deleteScriptObject(invalidCursorObject->name));
        assert(utilityScript->callObjectMethod(canvas->name,"renderFront",{VMValue(1)}));
        if (Engine::instance().hasPlatform()) assert(Engine::instance().platform().renderFrontEnabled());
        assert(utilityScript->callObjectMethod(canvas->name,"renderFront",{VMValue(0)}));
        if (Engine::instance().hasPlatform()) assert(!Engine::instance().platform().renderFrontEnabled());
        utilityScript->execute("new GuiControl(CanvasContentProbeA) {}; new GuiControl(CanvasContentProbeB) {};"
                               "function CanvasContentProbeA::onWake(%this) { $canvasContentA = \"awake\"; }"
                               "function CanvasContentProbeA::onSleep(%this) { $canvasContentA = \"sleep\"; }"
                               "function CanvasContentProbeB::onWake(%this) { $canvasContentB = \"awake\"; }");
        auto* contentA=providerEngine.findObject("CanvasContentProbeA");
        auto* contentB=providerEngine.findObject("CanvasContentProbeB");
        assert(contentA&&contentB);
        assert(utilityScript->callObjectMethod(canvas->name,"setContent",{VMValue(contentA->name)}));
        assert(canvasNatives.at("getcontent")({}).toInt()==providerEngine.objectId(contentA));
        assert(utilityScript->getGlobal("$canvasContentA").toString()=="awake");
        assert(utilityScript->callObjectMethod(canvas->name,"setContent",{VMValue(contentB->name)}));
        assert(canvasNatives.at("getcontent")({}).toInt()==providerEngine.objectId(contentB));
        assert(utilityScript->getGlobal("$canvasContentA").toString()=="sleep"&&
               utilityScript->getGlobal("$canvasContentB").toString()=="awake");
        auto* contentBControl=gui.findControl(contentB->name);
        assert(contentBControl);
        contentBControl->fields["hideCursor"]="1";
        assert(utilityScript->callObjectMethod(canvas->name,"updateCursorState",{}));
        assert(!gui.isCursorOn());
        contentBControl->fields["bypassHideCursor"]="1";
        assert(utilityScript->callObjectMethod(canvas->name,"updateCursorState",{}));
        assert(gui.isCursorOn());
        contentBControl->fields.erase("hideCursor");
        contentBControl->fields.erase("bypassHideCursor");
        utilityScript->execute("new GuiControl(CanvasDialogProbe) {}; new GuiTextEditCtrl(CanvasDialogEditProbe) {};"
                               "function CanvasDialogProbe::onWake(%this) { $canvasDialogWake++; }"
                               "function CanvasDialogProbe::onSleep(%this) { $canvasDialogSleep++; }");
        auto* dialogProbe=providerEngine.findObject("CanvasDialogProbe");
        auto* dialogEditObject=providerEngine.findObject("CanvasDialogEditProbe");
        auto* dialogControl=dialogProbe?gui.soToGui(dialogProbe->name,nullptr):nullptr;
        auto* dialogEdit=dialogEditObject?gui.soToGui(dialogEditObject->name,nullptr):nullptr;
        assert(dialogProbe&&dialogEditObject&&dialogControl&&dialogEdit);
        dialogControl->children.push_back(dialogEdit);
        dialogEdit->parent=dialogControl;
        assert(utilityScript->callObjectMethod(canvas->name,"pushDialog",
                                               {VMValue(dialogProbe->name),VMValue(5)}));
        assert(gui.getDialog(gui.dialogCount()-1)->name==dialogProbe->name);
        assert(utilityScript->getGlobal("$canvasDialogWake").toInt()==1);
        assert(gui.makeFirstResponder(dialogEdit->name,true)&&gui.getFocused()==dialogEdit);
        assert(utilityScript->callObjectMethod(canvas->name,"popDialog",{VMValue(dialogProbe->name)}));
        assert(utilityScript->getGlobal("$canvasDialogSleep").toInt()==1&&gui.getFocused()==nullptr);
        assert(utilityScript->callObjectMethod(canvas->name,"pushDialog",
                                               {VMValue(dialogProbe->name),VMValue(3)}));
        assert(utilityScript->callObjectMethod(canvas->name,"popLayer",{VMValue(3)}));
        assert(utilityScript->getGlobal("$canvasDialogWake").toInt()==2&&
               utilityScript->getGlobal("$canvasDialogSleep").toInt()==2);
        dialogEdit->parent=nullptr;
        dialogControl->children.clear();
        assert(providerEngine.deleteScriptObject(dialogEditObject->name));
        assert(providerEngine.deleteScriptObject(dialogProbe->name));
        assert(providerEngine.deleteScriptObject(contentB->name));
        assert(providerEngine.deleteScriptObject(contentA->name));
        utilityScript->execute("new GuiControlProfile(GuiControlAuditProfile) {};"
                               "new GuiControl(GuiBaseValueProbe) { text = \"original\";"
                               " minExtent = \"15 12\"; };");
        auto* baseValueObject=providerEngine.findObject("GuiBaseValueProbe");
        auto* baseValueControl=gui.soToGui("GuiBaseValueProbe",nullptr);
        assert(baseValueObject&&baseValueControl&&baseValueControl->text=="original");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setValue",{VMValue("changed")}));
        assert(baseValueControl->text=="original");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getValue",{},&result));
        assert(result.toString().empty());
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setProfile",
                                               {VMValue("GuiControlAuditProfile")}));
        assert(baseValueControl->profileName == "GuiControlAuditProfile");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setProfile",
                                               {VMValue("MissingGuiControlProfile")}));
        assert(baseValueControl->profileName == "GuiControlAuditProfile");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setPosition",
                                               {VMValue(11),VMValue(22)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getPosition",{},&result));
        assert(result.toString() == "11 22");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setExtent",
                                               {VMValue(123),VMValue(45)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getExtent",{},&result));
        assert(result.toString() == "123 45");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getMinExtent",{},&result));
        assert(result.toString() == "15 12");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setVisible",{VMValue(0)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"isVisible",{},&result));
        assert(result.toInt() == 0);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setActive",{VMValue(0)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"isActive",{},&result));
        assert(result.toInt() == 0);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"isAwake",{},&result));
        assert(result.toInt() == 0);
        gui.dialogStackForDebug().push_back(baseValueControl);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"isAwake",{},&result));
        assert(result.toInt()==1);
        gui.dialogStackForDebug().clear();
        assert(utilityScript->callObjectMethod(baseValueObject->name,"isAwake",{},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"makeFirstResponder",{VMValue(0)}));
        assert(gui.getFocused() == nullptr);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setVisible",{VMValue(1)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setActive",{VMValue(1)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"makeFirstResponder",{VMValue(1)}));
        assert(gui.getFocused() == baseValueControl);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setVisible",{VMValue(0)}));
        assert(gui.getFocused() == nullptr);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setVisible",{VMValue(1)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"makeFirstResponder",{VMValue(1)}));
        assert(gui.getFocused() == baseValueControl);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setActive",{VMValue(0)}));
        assert(gui.getFocused() == nullptr);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setActive",{VMValue(1)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"makeFirstResponder",{VMValue(0)}));
        assert(gui.getFocused() == nullptr);
        assert(utilityScript->callObjectMethod(baseValueObject->name,"resize",
                                               {VMValue(4),VMValue(5),VMValue(200),VMValue(90)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getPosition",{},&result));
        assert(result.toString() == "4 5");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getExtent",{},&result));
        assert(result.toString() == "200 90");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"resize",
                                               {VMValue(0),VMValue(0),VMValue(1),VMValue(1)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getExtent",{},&result));
        assert(result.toString() == "15 12");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setExtent",{VMValue(1),VMValue(1)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getExtent",{},&result));
        assert(result.toString() == "15 12");
        assert(utilityScript->callObjectMethod(baseValueObject->name,"setPosition",{VMValue(7),VMValue(8)}));
        assert(utilityScript->callObjectMethod(baseValueObject->name,"getPosition",{},&result));
        assert(result.toString() == "7 8");
        assert(providerEngine.deleteScriptObject(baseValueObject->name));
        assert(providerEngine.deleteScriptObject("GuiControlAuditProfile"));
        assert(providerEngine.deleteScriptObject(canvas->name));
        utilityScript->execute("new TerrainEditor(TerrainEditorCommandProbe) {};");
        auto* terrainEditor=providerEngine.findObject("TerrainEditorCommandProbe");
        assert(terrainEditor);
        auto* terrainEditorControl=gui.soToGui(terrainEditor->name,nullptr);
        assert(terrainEditorControl);
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getNumActions",{},&result));
        assert(result.toInt()==16);
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getActionName",{VMValue(0)},&result));
        assert(result.toString()=="select");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getActionName",{VMValue(15)},&result));
        assert(result.toString()=="clearModified");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getCurrentAction",{},&result));
        assert(result.toString()=="select");
        const auto& terrainNatives=utilityScript->getNatives();
        assert(terrainNatives.count("terraineditor::setaction"));
        terrainNatives.at("terraineditor::setaction")({VMValue(terrainEditor->name),VMValue("raiseHeight")});
        assert(terrainEditorControl->fields["terrainEditorCurrentAction"]=="raiseHeight");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getCurrentAction",{},&result));
        assert(result.toString()=="raiseHeight");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setAction",{VMValue("unknown")}));
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getCurrentAction",{},&result));
        assert(result.toString()=="raiseHeight");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setBrushPos",{VMValue(3),VMValue(4)}));
        assert(utilityScript->callObjectMethod(terrainEditor->name,"getBrushPos",{},&result));
        assert(result.toString()=="3 4");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setBrushSize",{VMValue(1),VMValue(40)}));
        terrainEditorControl=gui.findControl(terrainEditor->name);
        assert(terrainEditorControl&&terrainEditorControl->fields["terrainEditorBrushWidth"]=="1"&&
               terrainEditorControl->fields["terrainEditorBrushHeight"]=="40");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setBrushSize",{VMValue(0),VMValue(41)}));
        assert(terrainEditorControl->fields["terrainEditorBrushWidth"]=="1"&&
               terrainEditorControl->fields["terrainEditorBrushHeight"]=="40");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setBrushType",{VMValue("box")}));
        assert(terrainEditorControl->fields["terrainEditorBrushType"]=="box");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setBrushType",{VMValue("invalid")}));
        assert(terrainEditorControl->fields["terrainEditorBrushType"]=="box");
        terrainEditorControl->fields["terrainEditorSelectionCount"]="2";
        terrainEditorControl->fields["terrainEditorSelectionWeightCount"]="2";
        terrainEditorControl->fields["terrainEditorSelectionWeight0"]="0.25";
        assert(utilityScript->callObjectMethod(terrainEditor->name,"resetSelWeights",{VMValue(1)}));
        assert(terrainEditorControl->fields["terrainEditorSelectionWeightCount"]=="0");
        assert(!terrainEditorControl->fields.count("terrainEditorSelectionWeight0"));
        assert(utilityScript->callObjectMethod(terrainEditor->name,"clearSelection",{}));
        assert(terrainEditorControl->fields["terrainEditorSelectionCount"]=="0");
        assert(!terrainEditorControl->fields.count("terrainEditorSelectionWeight0"));
        terrainEditorControl->fields["terrainEditorModified"]="1";
        terrainEditorControl->fields["terrainEditorModifiedSquareCount"]="3";
        assert(utilityScript->callObjectMethod(terrainEditor->name,"clearModifiedFlags",{}));
        assert(terrainEditorControl->fields["terrainEditorModified"]=="0"&&
               terrainEditorControl->fields["terrainEditorModifiedSquareCount"]=="0");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"processAction",
                                                {VMValue("setModified")}));
        assert(terrainEditorControl->fields["terrainEditorModified"]=="0");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"processAction",
                                                {VMValue("clearModified")}));
        assert(terrainEditorControl->fields["terrainEditorModified"]=="0"&&
               terrainEditorControl->fields["terrainEditorModifiedSquareCount"]=="0");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setLoneBaseMaterial",
                                               {VMValue("Badlands.DirtBumpy")}));
        assert(terrainEditorControl->fields["terrainEditorLoneBaseMaterial"]=="Badlands.DirtBumpy");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"pushBaseMaterialInfo",{}));
        assert(utilityScript->callObjectMethod(terrainEditor->name,"setLoneBaseMaterial",
                                               {VMValue("Badlands.DirtChipped")}));
        assert(utilityScript->callObjectMethod(terrainEditor->name,"popBaseMaterialInfo",{}));
        assert(terrainEditorControl->fields["terrainEditorLoneBaseMaterial"]=="Badlands.DirtBumpy"&&
               terrainEditorControl->fields["terrainEditorBaseMaterialStackCount"]=="0");
        assert(utilityScript->callObjectMethod(terrainEditor->name,"popBaseMaterialInfo",{}));
        assert(terrainEditorControl->fields["terrainEditorLoneBaseMaterial"]=="Badlands.DirtBumpy");
        utilityScript->execute("new TerrainBlock(TerrainEditorTerrainProbe) {};");
        auto* terrainObject=providerEngine.findObject("TerrainEditorTerrainProbe");
        assert(terrainObject);
        const auto& attachNatives=utilityScript->getNatives();
        assert(attachNatives.count("terraineditor::attachterrain"));
        attachNatives.at("terraineditor::attachterrain")(
            {VMValue(terrainEditor->name),VMValue(terrainObject->name)});
        assert(terrainEditorControl->fields["terrainEditorTerrain"]==
               providerEngine.objectKey(terrainObject));
        attachNatives.at("terraineditor::attachterrain")(
            {VMValue(terrainEditor->name),VMValue("missingTerrainBlock")});
        assert(!terrainEditorControl->fields.count("terrainEditorTerrain"));
        attachNatives.at("terraineditor::attachterrain")(
            {VMValue(terrainEditor->name),VMValue(terrainObject->name)});
        TerrainBlock* terrain=Engine::instance().hasGame()?Engine::instance().game().world().terrain():nullptr;
        if (terrain&&terrain->loaded&&terrain->size>16) {
            const auto& terraNatives=utilityScript->getNatives();
            const auto originalTerraformerHeights=terrain->heights;
            const auto originalTerraformerEmpty=terrain->emptySquares;
            const std::string terrainDataImage="torch_terraformer_world_data.png";
            assert(terraNatives.at("terraformer::setterraininfo")(
                {VMValue("TerrainDataProbe"),VMValue(terrain->size),VMValue((int)terrain->squareSize),
                 VMValue(0),VMValue(1000),VMValue(0)}).toString().empty());
            assert(terraNatives.at("terraformer::terraindata")(
                {VMValue("TerrainDataProbe"),VMValue("heightRegister")}).toInt()==1);
            assert(terraNatives.at("terraformer::savegreyscale")(
                {VMValue("TerrainDataProbe"),VMValue("heightRegister"),VMValue(terrainDataImage)}).toInt()==1);
            int terrainDataWidth=0,terrainDataHeight=0;
            unsigned char* terrainDataPixels=stbi_load(terrainDataImage.c_str(),&terrainDataWidth,&terrainDataHeight,nullptr,1);
            assert(terrainDataPixels&&terrainDataWidth==terrain->size&&terrainDataHeight==terrain->size);
            const uint8_t expectedTerrainPixel=(uint8_t)std::lround(
                std::clamp(terrain->heights[0]/1000.0f,0.0f,1.0f)*255.0f);
            assert(terrainDataPixels[0]==expectedTerrainPixel);
            stbi_image_free(terrainDataPixels);
            std::remove(terrainDataImage.c_str());
            const auto originalTextureNames=terrain->textureNames;
            const auto originalMaterials0=terrain->splatPixels0;
            const auto originalMaterials1=terrain->splatPixels1;
            terrain->textureNames={"Badlands.DirtBumpy","Badlands.DirtChipped",""};
            assert(attachNatives.at("terraineditor::getnumtextures")(
                {VMValue(terrainEditor->name)}).toInt()==2);
            assert(attachNatives.at("terraineditor::gettexturename")(
                {VMValue(terrainEditor->name),VMValue(0)}).toString()=="terrain/Badlands.DirtBumpy");
            assert(attachNatives.at("terraineditor::gettexturename")(
                {VMValue(terrainEditor->name),VMValue(1)}).toString()=="terrain/Badlands.DirtChipped");
            assert(attachNatives.at("terraineditor::gettexturename")(
                {VMValue(terrainEditor->name),VMValue(2)}).toString().empty());
            attachNatives.at("terraineditor::setlonebasematerial")(
                {VMValue(terrainEditor->name),VMValue("Badlands.DirtChipped")});
            terrainEditorControl->fields["terrainEditorMaterialIndex"]="-1";
            terrainEditorControl->fields["terrainEditorBrushX"]="8";
            terrainEditorControl->fields["terrainEditorBrushY"]="8";
            terrainEditorControl->fields["terrainEditorBrushWidth"]="2";
            terrainEditorControl->fields["terrainEditorBrushHeight"]="2";
            terrainEditorControl->fields["terrainEditorBrushType"]="box";
            terrainEditorControl->fields["terrainEditorActionValue"]="1";
            terrainEditorControl->fields["processUsesBrush"]="1";
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("setMaterialGroup")});
            const size_t paintedOffset=((size_t)8*terrain->size+8)*4;
            assert(terrain->splatPixels0.size()==(size_t)terrain->size*terrain->size*4);
            assert(terrain->splatPixels0[paintedOffset+1]>0);
            const auto paintedMaterials0=terrain->splatPixels0;
            const auto paintedMaterials1=terrain->splatPixels1;
            attachNatives.at("terraineditor::buildmaterialmap")({VMValue(terrainEditor->name)});
            assert(terrainEditorControl->fields["terrainEditorMaterialMapCount"]=="2"&&
                   terrainEditorControl->fields["terrainEditorMaterialMapBuilt"]=="1");
            assert(std::strtod(terrainEditorControl->fields["terrainEditorMaterialCoverage1"].c_str(),nullptr)>0.0);
            attachNatives.at("terraineditor::undo")({VMValue(terrainEditor->name)});
            assert(terrain->splatPixels0==originalMaterials0&&terrain->splatPixels1==originalMaterials1);
            attachNatives.at("terraineditor::redo")({VMValue(terrainEditor->name)});
            assert(terrain->splatPixels0==paintedMaterials0&&terrain->splatPixels1==paintedMaterials1);
            attachNatives.at("terraineditor::undo")({VMValue(terrainEditor->name)});
            assert(terrain->splatPixels0==originalMaterials0&&terrain->splatPixels1==originalMaterials1);
            terrain->textureNames=originalTextureNames;
            const auto mirrorHeights=terrain->heights;
            const auto mirrorEmpty=terrain->emptySquares;
            const auto mirrorMaterials0=terrain->splatPixels0;
            const auto mirrorMaterials1=terrain->splatPixels1;
            attachNatives.at("terraineditor::mirrorterrain")(
                {VMValue(terrainEditor->name),VMValue(6)});
            assert(terrainEditorControl->fields["terrainEditorModified"]=="1");
            assert(terrain->heights!=mirrorHeights||terrain->emptySquares!=mirrorEmpty||
                   terrain->splatPixels0!=mirrorMaterials0||terrain->splatPixels1!=mirrorMaterials1);
            attachNatives.at("terraineditor::undo")({VMValue(terrainEditor->name)});
            assert(terrain->heights==mirrorHeights&&terrain->emptySquares==mirrorEmpty&&
                   terrain->splatPixels0==mirrorMaterials0&&terrain->splatPixels1==mirrorMaterials1);
            const auto before=terrain->heights;
            terrainEditorControl->fields["terrainEditorBrushX"]="8";
            terrainEditorControl->fields["terrainEditorBrushY"]="8";
            terrainEditorControl->fields["terrainEditorBrushWidth"]="2";
            terrainEditorControl->fields["terrainEditorBrushHeight"]="2";
            terrainEditorControl->fields["terrainEditorBrushType"]="box";
            terrainEditorControl->fields["terrainEditorActionValue"]="2";
            attachNatives.at("terraineditor::processaction")({VMValue(terrainEditor->name)});
            assert(terrainEditorControl->fields["terrainEditorProcessedActions"]=="1");
            assert(terrain->heights!=before);
            attachNatives.at("terraineditor::undo")({VMValue(terrainEditor->name)});
            assert(terrain->heights==before);
            attachNatives.at("terraineditor::redo")({VMValue(terrainEditor->name)});
            assert(terrain->heights!=before);
            attachNatives.at("terraineditor::undo")({VMValue(terrainEditor->name)});
            assert(terrain->heights==before);
            terrainEditorControl->fields["processUsesBrush"]="0";
            terrainEditorControl->fields["terrainEditorSelectionCount"]="2";
            terrainEditorControl->fields["terrainEditorSelection0"]="8 8 1 1";
            terrainEditorControl->fields["terrainEditorSelection1"]="9 8 0.5 0";
            terrainEditorControl->fields["terrainEditorActionValue"]="2";
            const size_t selectedA=(size_t)8*terrain->size+8,selectedB=(size_t)8*terrain->size+9;
            const float selectedHeightA=terrain->heights[selectedA],selectedHeightB=terrain->heights[selectedB];
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("raiseHeight")});
            assert(terrain->heights[selectedA]==selectedHeightA+2.0f&&
                   terrain->heights[selectedB]==selectedHeightB+1.0f&&
                   terrain->modifiedSquares[selectedA]==1&&terrain->modifiedSquares[selectedB]==1);
            attachNatives.at("terraineditor::undo")({VMValue(terrainEditor->name)});
            assert(terrain->heights[selectedA]==selectedHeightA&&terrain->heights[selectedB]==selectedHeightB);
            terrainEditorControl->fields["terrainEditorSelectionCount"]="1";
            terrainEditorControl->fields["terrainEditorSelection0"]="8 8 1 1";
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("setEmpty")});
            assert(terrain->emptySquares[selectedA]==1);
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("clearEmpty")});
            assert(terrain->emptySquares[selectedA]==0);
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("setModified")});
            assert(terrain->modifiedSquares[selectedA]==1);
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("clearModified")});
            assert(terrain->modifiedSquares[selectedA]==0);
            terrainEditorControl->fields["softSelectRadius"]="2";
            terrainEditorControl->fields["softSelectFilter"]="1 0";
            attachNatives.at("terraineditor::processaction")(
                {VMValue(terrainEditor->name),VMValue("softSelect")});
            assert(terrainEditorControl->fields["terrainEditorSelectionCount"]=="13"&&
                   terrainEditorControl->fields["terrainEditorSelection1"]=="8 6 0.000000 0");
            attachNatives.at("terraineditor::clearselection")({VMValue(terrainEditor->name)});
            terrainEditorControl->fields["processUsesBrush"]="1";
            const std::string terrainSetRegister="TerrainSetProbe";
            assert(terraNatives.at("terraformer::setterraininfo")(
                {VMValue(terrainSetRegister),VMValue(terrain->size),VMValue((int)terrain->squareSize),
                 VMValue(0),VMValue(100),VMValue(0)}).toString().empty());
            assert(terraNatives.at("terraformer::fbm")(
                {VMValue(terrainSetRegister),VMValue("generated"),VMValue(3),VMValue(0.5),
                 VMValue("Normal"),VMValue(1234)}).toString().empty());
            assert(terraNatives.at("terraformer::setterrain")(
                {VMValue(terrainSetRegister),VMValue("generated")}).toInt()==1);
            assert(terrain->heights!=originalTerraformerHeights&&
                   terrain->splatPixels0.size()==(size_t)terrain->size*terrain->size*4);
            terrain->heights=originalTerraformerHeights;
            terrain->emptySquares=originalTerraformerEmpty;
            terrain->textureNames=originalTextureNames;
            terrain->splatPixels0=originalMaterials0;
            terrain->splatPixels1=originalMaterials1;
            terrain->loadMaterialTextures();
            if (terrain->splatPixels0.size()==(size_t)terrain->size*terrain->size*4)
                terrain->splatMap.loadRaw(terrain->splatPixels0.data(),terrain->size,terrain->size,4);
            else terrain->splatMap.destroy();
            if (terrain->splatPixels1.size()==(size_t)terrain->size*terrain->size*4)
                terrain->splatMap2.loadRaw(terrain->splatPixels1.data(),terrain->size,terrain->size,4);
            else terrain->splatMap2.destroy();
            for (auto& mesh:terrain->meshes) mesh.destroy();
            terrain->meshes.clear();
            terrain->lightmap.destroy();
            terrain->lightmapNdotL.clear();
            terrain->lightmapSize=0;
            terrain->generateMesh();
            terrain->bakeLightmap();
        }
        assert(providerEngine.deleteScriptObject(terrainObject->name));
        assert(providerEngine.deleteScriptObject(terrainEditor->name));
        utilityScript->execute("new GuiTextListCtrl(ListValueNativeProbe) {};");
        auto* list=providerEngine.findObject("ListValueNativeProbe");
        assert(list);
        assert(utilityScript->callObjectMethod(list->name,"addRow",
                                               {VMValue(27),VMValue("Selected text")},&result));
        assert(utilityScript->callObjectMethod(list->name,"setSelectedRow",{VMValue(0)}));
        assert(utilityScript->callObjectMethod(list->name,"getValue",{},&result));
        assert(result.toString()=="Selected text");
        assert(providerEngine.deleteScriptObject(list->name));
        if (Engine::instance().hasGame() && Engine::instance().game().world().terrain()) {
            utilityScript->execute("new GuiTerrPreviewCtrl(TerrainPreviewNativeProbe) {};");
            auto* preview=providerEngine.findObject("TerrainPreviewNativeProbe");
            assert(preview);
            auto* previewControl=gui.findControl(preview->name);
            assert(!previewControl);
            assert(utilityScript->callObjectMethod(preview->name,"reset",{}));
            previewControl=gui.findControl(preview->name);
            assert(previewControl);
            assert(previewControl->fields["terrainPreviewRootX"]=="0");
            assert(previewControl->fields["terrainPreviewRootY"]=="0");
            assert(utilityScript->callObjectMethod(preview->name,"getRoot",{},&result));
            assert(result.toString()=="0.000000 0.000000");
            assert(previewControl->terraformerPreview.width==128);
            assert(utilityScript->callObjectMethod(preview->name,"setOrigin",
                                                   {VMValue(12),VMValue(7)}));
            assert(previewControl->fields["terrainPreviewOriginX"]=="12.000000");
            assert(previewControl->fields["terrainPreviewOriginY"]=="-7.000000");
            assert(utilityScript->callObjectMethod(preview->name,"getOrigin",{},&result));
            assert(result.toString()=="12.000000 7.000000");
            assert(utilityScript->callObjectMethod(preview->name,"setRoot",{}));
            assert(previewControl->fields["terrainPreviewRootX"]=="12.000000");
            assert(previewControl->fields["terrainPreviewRootY"]=="-7.000000");
            assert(previewControl->fields["terrainPreviewOriginX"]=="0");
            assert(utilityScript->callObjectMethod(preview->name,"reset",{}));
            assert(previewControl->fields["terrainPreviewRootX"]=="0");
            assert(utilityScript->callObjectMethod(preview->name,"setValue",
                                                   {VMValue("10 20 3 4")}));
            assert(utilityScript->callObjectMethod(preview->name,"getValue",{},&result));
            assert(result.toString()=="10.000000 20.000000 3.000000 4.000000");
            assert(providerEngine.deleteScriptObject(preview->name));
        }
        assert(providerEngine.deleteScriptObject(object->name));
        Engine::instance().gui=previousGui;
    }
    {
        utilityScript->execute(
            "new Item(ItemNativeProbe) { static = \"1\"; rotate = \"1\"; };"
            "new BeaconObject(BeaconTypeNativeProbe) {};"
            "new StaticShape(StaticShapeNativeProbe) {};"
            "new ShapeBase(ItemCollisionTarget) {};"
            "new Camera(CameraNativeProbe) {};"
            "new FlyingVehicle(FlyingNativeProbe) {};"
            "new HoverVehicle(HoverNativeProbe) {};");
        auto* item=providerEngine.findObject("ItemNativeProbe");
        auto* beacon=providerEngine.findObject("BeaconTypeNativeProbe");
        auto* staticShape=providerEngine.findObject("StaticShapeNativeProbe");
        auto* target=providerEngine.findObject("ItemCollisionTarget");
        auto* camera=providerEngine.findObject("CameraNativeProbe");
        auto* flying=providerEngine.findObject("FlyingNativeProbe");
        auto* hover=providerEngine.findObject("HoverNativeProbe");
        assert(item&&beacon&&staticShape&&target&&camera&&flying&&hover);
        VMValue result;
        assert(utilityScript->callObjectMethod(camera->name,"getPosition",{},&result));
        assert(result.toString()=="0.000000 0.000000 100.000000");
        assert(utilityScript->callObjectMethod(camera->name,"setOrbitMode",
                                               {VMValue(target->name),VMValue("10 20 30 0 0 1 0"),
                                                VMValue(2),VMValue(5),VMValue(3),VMValue(1)}));
        auto* cameraEngine=dynamic_cast<Camera*>(camera->engine.get());
        const Point3F orbitCenter=SimContainer::worldBoxCenter(target);
        assert(cameraEngine&&cameraEngine->mode==Camera::OrbitObjectMode&&
               cameraEngine->orbitObject==target->name);
        assert(cameraEngine->observingClientObject);
        assert(std::fabs(cameraEngine->curOrbitDist-3.0f)<1e-5f&&
               std::fabs(cameraEngine->transform[3]-orbitCenter.x)<1e-5f&&
               std::fabs(cameraEngine->transform[7]-(orbitCenter.y-3.0f))<1e-5f&&
               std::fabs(cameraEngine->transform[11]-orbitCenter.z)<1e-5f);
        assert(utilityScript->callObjectMethod(camera->name,"getPosition",{},&result));
        char expectedOrbitCameraPosition[128];
        std::snprintf(expectedOrbitCameraPosition,sizeof(expectedOrbitCameraPosition),"%f %f %f",
                      orbitCenter.x,orbitCenter.y-3.0f,orbitCenter.z);
        assert(result.toString()==expectedOrbitCameraPosition);
        const std::array<float,3> orbitCameraPosition={cameraEngine->transform[3],cameraEngine->transform[7],
                                                        cameraEngine->transform[11]};
        assert(utilityScript->callObjectMethod(camera->name,"setFlyMode",{}));
        assert(cameraEngine->mode==Camera::FlyMode&&cameraEngine->orbitObject.empty()&&
               !cameraEngine->observingClientObject);
        assert(cameraEngine->transform[3]==orbitCameraPosition[0]&&
               cameraEngine->transform[7]==orbitCameraPosition[1]&&
               cameraEngine->transform[11]==orbitCameraPosition[2]);
        assert(utilityScript->callObjectMethod(camera->name,"setOrbitMode",
            {VMValue("MissingOrbitTarget"),VMValue("0 0 0 0 0 1 0"),VMValue(2),VMValue(5),VMValue(3)}));
        assert(cameraEngine->mode==Camera::FlyMode&&cameraEngine->orbitObject.empty());
        assert(utilityScript->callObjectMethod(camera->name,"getForwardVector",{},&result));
        assert(result.toString()=="0 1 0");
        assert(utilityScript->callObjectMethod(camera->name,"getScale",{},&result));
        assert(result.toString()=="1 1 1");
        assert(utilityScript->callObjectMethod(camera->name,"setScale",{VMValue("2 3 4")}));
        assert(utilityScript->callObjectMethod(camera->name,"getScale",{},&result));
        assert(result.toString()=="2 3 4");
        assert(utilityScript->callObjectMethod(staticShape->name,"setScale",{VMValue("0 1 1")}));
        assert(utilityScript->callObjectMethod(staticShape->name,"getScale",{},&result));
        assert(result.toString()=="0 1 1");
        assert(utilityScript->callObjectMethod(beacon->name,"setBeaconType",{VMValue("friend")}));
        assert(utilityScript->callObjectMethod(beacon->name,"getBeaconType",{},&result));
        assert(result.toString()=="friend");
        assert(utilityScript->callObjectMethod(beacon->name,"setBeaconType",{VMValue("Friend")}));
        assert(utilityScript->callObjectMethod(beacon->name,"getBeaconType",{},&result));
        assert(result.toString()=="friend");
        assert(utilityScript->callObjectMethod(item->name,"isStatic",{},&result)&&result.toInt()==1);
        assert(utilityScript->callObjectMethod(item->name,"isRotating",{},&result)&&result.toInt()==1);
        assert(utilityScript->callObjectMethod(item->name,"getTarget",{},&result)&&result.toInt()==-1);
        assert(utilityScript->callObjectMethod(item->name,"setTarget",{VMValue(17)},&result));
        assert(utilityScript->callObjectMethod(item->name,"getTarget",{},&result)&&result.toInt()==17);
        assert(utilityScript->callObjectMethod(item->name,"setTarget",{VMValue(-2)},&result));
        assert(utilityScript->callObjectMethod(item->name,"getTarget",{},&result)&&result.toInt()==17);
        assert(utilityScript->callObjectMethod(item->name,"getDataBlock",{},&result)&&result.toInt()==0);
        utilityScript->execute("new ItemData(ItemDataBlockProbe) {};");
        auto* itemData=providerEngine.findObject("ItemDataBlockProbe");
        assert(itemData);
        assert(utilityScript->callObjectMethod(item->name,"setDataBlock",{VMValue(itemData->name)},&result));
        assert(result.toInt()==1);
        assert(utilityScript->callObjectMethod(item->name,"getDataBlock",{},&result));
        assert(result.toInt()==providerEngine.objectId(itemData));
        assert(utilityScript->callObjectMethod(item->name,"setDataBlock",
                                               {VMValue("MissingGameBaseData")},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(item->name,"getDataBlock",{},&result));
        assert(result.toInt()==providerEngine.objectId(itemData));
        item->fields.erase("dataBlock");
        assert(providerEngine.deleteScriptObject(itemData->name));
        assert(utilityScript->callObjectMethod(item->name,"setDataBlock",{VMValue("MissingGameBaseData")},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(item->name,"getLastStickyPos",{},&result));
        assert(result.toString()=="0 0 0");
        assert(utilityScript->callObjectMethod(item->name,"getLastStickyNormal",{},&result));
        assert(result.toString()=="0 0 1");
        auto* itemState=dynamic_cast<ItemObject*>(item->engine.get());
        assert(itemState);
        itemState->stickyPos[0]=1.25f; itemState->stickyPos[1]=-2.5f; itemState->stickyPos[2]=3.75f;
        itemState->stickyNormal[0]=0.0f; itemState->stickyNormal[1]=1.0f; itemState->stickyNormal[2]=0.0f;
        assert(utilityScript->callObjectMethod(item->name,"getLastStickyPos",{},&result));
        assert(result.toString()=="1.25 -2.5 3.75");
        assert(utilityScript->callObjectMethod(item->name,"getLastStickyNormal",{},&result));
        assert(result.toString()=="0 1 0");
        assert(utilityScript->callObjectMethod(item->name,"setCollisionTimeout",{VMValue(target->name)},&result));
        assert(result.toInt()==1);
        assert(utilityScript->callObjectMethod(item->name,"setCollisionTimeout",
                                               {VMValue(providerEngine.objectId(target))},&result));
        assert(result.toInt()==1);
        assert(itemState&&itemState->collisionObject==std::to_string(providerEngine.objectId(target))&&
               itemState->collisionTimeout==15);
        assert(utilityScript->callObjectMethod(item->name,"blowup",{},&result));
        assert(dynamic_cast<ItemObject*>(item->engine.get())->blowApart&&
               (dynamic_cast<ItemObject*>(item->engine.get())->pendingMask&ShapeBase::DamageMask));
        assert(utilityScript->callObjectMethod(staticShape->name,"blowup",{},&result));
        assert(dynamic_cast<StaticShapeObject*>(staticShape->engine.get())->blowApart&&
               (dynamic_cast<StaticShapeObject*>(staticShape->engine.get())->pendingMask&ShapeBase::DamageMask));
        assert(utilityScript->callObjectMethod(staticShape->name,"setPoweredState",{VMValue(1)},&result));
        assert(utilityScript->callObjectMethod(staticShape->name,"getPoweredState",{},&result)&&result.toInt()==1);
        auto* poweredShape=dynamic_cast<StaticShapeObject*>(staticShape->engine.get());
        assert(poweredShape&&(poweredShape->pendingMask&StaticShapeObject::PoweredMask));
        assert(utilityScript->callObjectMethod(hover->name,"blowup",{},&result));
        assert(dynamic_cast<VehicleObject*>(hover->engine.get())->blowApart&&
               (dynamic_cast<VehicleObject*>(hover->engine.get())->pendingMask&ShapeBase::DamageMask));
        assert(utilityScript->callObjectMethod(flying->name,"useCreateHeight",{VMValue(1)},&result));
        auto* flyingVehicle=dynamic_cast<FlyingVehicleObject*>(flying->engine.get());
        assert(flyingVehicle&&flyingVehicle->createHeightEnabled());
        assert(utilityScript->callObjectMethod(flying->name,"useCreateHeight",{VMValue(0)},&result));
        assert(!flyingVehicle->createHeightEnabled());
        for (const char* name:{"ItemNativeProbe","BeaconTypeNativeProbe","StaticShapeNativeProbe","ItemCollisionTarget","CameraNativeProbe","FlyingNativeProbe","HoverNativeProbe"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        utilityScript->execute("datablock ShapeBaseData(MountParityData) {};"
                               "function MountParityData::onMount(%data,%obj,%mount,%node) {"
                               "  $mountCallback = %obj @ \":\" @ %mount @ \":\" @ %node; }"
                               "function MountParityData::onUnmount(%data,%obj,%mount,%node) {"
                               "  $unmountCallback = %obj @ \":\" @ %mount @ \":\" @ %node; }"
                               "new ShapeBase(MountParentProbe) {};"
                               "new ShapeBase(MountChildProbe) { dataBlock = MountParityData; };");
        auto* parentObject=providerEngine.findObject("MountParentProbe");
        auto* childObject=providerEngine.findObject("MountChildProbe");
        auto* parent=parentObject?dynamic_cast<ShapeBase*>(parentObject->engine.get()):nullptr;
        auto* child=childObject?dynamic_cast<ShapeBase*>(childObject->engine.get()):nullptr;
        assert(parentObject&&childObject&&parent&&child);
        VMValue mountResult;
        assert(utilityScript->callObjectMethod(parentObject->name,"mountObject",
                                               {VMValue(childObject->name),VMValue(3)},&mountResult));
        assert(mountResult.toInt()==1&&child->mount==providerEngine.objectKey(parentObject)&&
               child->mountNode==3&&parent->mounted==std::vector<std::string>{providerEngine.objectKey(childObject)});
        assert(child->pendingMask&ShapeBase::MountedMask);
        assert(utilityScript->getGlobal("$mountCallback").toString()==
               providerEngine.objectKey(childObject)+":"+providerEngine.objectKey(parentObject)+":3");
        parent->transform[3]=12.0f; parent->transform[7]=20.0f; parent->transform[11]=30.0f;
        child->processMove(nullptr);
        assert(child->transform[3]==12.0f&&child->transform[7]==20.0f&&child->transform[11]==30.0f);
        assert(utilityScript->callObjectMethod(parentObject->name,"unmountObject",
                                               {VMValue(childObject->name)},&mountResult));
        assert(child->mount.empty()&&parent->mounted.empty());
        assert(utilityScript->getGlobal("$unmountCallback").toString()==
               providerEngine.objectKey(childObject)+":"+providerEngine.objectKey(parentObject)+":3");
        assert(utilityScript->callObjectMethod(parentObject->name,"mountObject",
                                               {VMValue(childObject->name),VMValue(7)},&mountResult));
        assert(utilityScript->callObjectMethod(childObject->name,"unmount",{}));
        assert(child->mount.empty()&&parent->mounted.empty());
        assert(utilityScript->getGlobal("$unmountCallback").toString()==
               providerEngine.objectKey(childObject)+":"+providerEngine.objectKey(parentObject)+":7");
        for (const char* name:{"MountChildProbe","MountParentProbe","MountParityData"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        utilityScript->execute("new ClientTarget(ClientTargetNativeProbe) {};");
        auto* target=providerEngine.findObject("ClientTargetNativeProbe");
        assert(target);
        auto* clientTarget=dynamic_cast<ClientTargetObject*>(target->engine.get());
        assert(clientTarget&&clientTarget->type==-1);
        assert(utilityScript->callObjectMethod(target->name,"setText",{VMValue("initial") }));
        VMValue result;
        assert(utilityScript->callObjectMethod(target->name,"getTargetId",{},&result));
        assert(result.toInt()==-1);
        assert(utilityScript->callObjectMethod(target->name,"createWaypoint",{VMValue("Test waypoint")}));
        assert(clientTarget->type==ClientTargetObject::Waypoint&&clientTarget->text=="Test waypoint");
        assert(utilityScript->callObjectMethod(target->name,"getTargetId",{},&result));
        assert(result.toInt()>=32);
        assert(utilityScript->callObjectMethod(target->name,"setText",{VMValue("Renamed waypoint")}));
        assert(clientTarget->text=="Renamed waypoint");
        assert(utilityScript->callObjectMethod(target->name,"createWaypoint",{VMValue("Ignored duplicate")}));
        assert(clientTarget->text=="Renamed waypoint");
        assert(utilityScript->callObjectMethod(target->name,"addPotentialTask",{}));
        assert(clientTarget->type==ClientTargetObject::Waypoint);
        utilityScript->execute("new GameConnection(ServerConnection); new GameConnection(TargetServerProbe);");
        auto* serverConnection=EngineObjects::get<GameConnection>("ServerConnection");
        auto* targetServer=EngineObjects::get<GameConnection>("TargetServerProbe");
        assert(serverConnection&&targetServer);
        serverConnection->isServer=false;
        clientTarget->targetId=42;
        clientTarget->lastTargetPos[0]=7.0f;
        clientTarget->lastTargetPos[1]=8.0f;
        clientTarget->lastTargetPos[2]=9.0f;
        serverConnection->deliver=[targetServer](const std::vector<uint8_t>& packet) {
            targetServer->receivePacket(packet.data(),packet.size());
        };
        assert(utilityScript->callObjectMethod(target->name,"sendToServer",{}));
        serverConnection->checkPacketSend(1.0);
        assert(utilityScript->callObjectMethod("TargetServerProbe","getTargetId",{},&result));
        assert(result.toInt()==42);
        assert(utilityScript->callObjectMethod("TargetServerProbe","getTargetPos",{},&result));
        assert(result.toString()=="7.000000 8.000000 9.000000");
        assert(providerEngine.deleteScriptObject("ServerConnection"));
        assert(providerEngine.deleteScriptObject("TargetServerProbe"));
        assert(providerEngine.deleteScriptObject(target->name));
        utilityScript->execute("new ClientTarget(PotentialClientTargetNativeProbe) {};");
        auto* potential = providerEngine.findObject("PotentialClientTargetNativeProbe");
        assert(potential);
        auto* potentialTarget = dynamic_cast<ClientTargetObject*>(potential->engine.get());
        assert(potentialTarget);
        potentialTarget->type = ClientTargetObject::PotentialTask;
        assert(utilityScript->callObjectMethod(potential->name,"addPotentialTask",{}));
        assert(utilityScript->callObjectMethod(potential->name,"getTargetId",{},&result));
        const int potentialId = result.toInt();
        assert(potentialId >= 32);
        assert(utilityScript->callObjectMethod(potential->name,"addPotentialTask",{}));
        assert(utilityScript->callObjectMethod(potential->name,"getTargetId",{},&result));
        assert(result.toInt() == potentialId);
        assert(providerEngine.deleteScriptObject(potential->name));
        HUDTargetList::removeTargetsOfType(ClientTargetObject::PotentialTask);
        std::vector<std::string> potentialNames;
        for (int i=0;i<HUDTargetList::MaxPotentialTasks+1;++i) {
            const std::string name="PotentialLimitProbe"+std::to_string(i);
            utilityScript->execute("new ClientTarget("+name+") {};");
            auto* object=providerEngine.findObject(name.c_str());
            auto* entry=object?dynamic_cast<ClientTargetObject*>(object->engine.get()):nullptr;
            assert(entry);
            entry->type=ClientTargetObject::PotentialTask;
            assert(utilityScript->callObjectMethod(name,"addPotentialTask",{}));
            potentialNames.push_back(name);
            assert(HUDTargetList::count()<=HUDTargetList::MaxTargets);
            if (i==0) {
                const int index=HUDTargetList::entryByTarget(entry);
                assert(index>=0&&HUDTargetList::entry((uint32_t)index)->canTimeout);
            }
        }
        assert(providerEngine.findObject(potentialNames.front().c_str())==nullptr);
        for (size_t i=1;i<potentialNames.size();++i)
            if (providerEngine.findObject(potentialNames[i].c_str()))
                assert(providerEngine.deleteScriptObject(potentialNames[i]));
        assert(HUDTargetList::count()==0);
    }
    {
        utilityScript->execute("new SimObject(DebrisInitNativeProbe) {};");
        auto* debris=providerEngine.findObject("DebrisInitNativeProbe");
        assert(debris);
        VMValue result=utilityScript->getNatives().at("debris::init")(
            {VMValue(debris->name),VMValue("1 2 3"),VMValue("4 5 6")});
        assert(result.toString().empty());
        assert(debris->fields["position"].toString()=="1 2 3");
        assert(debris->fields["velocity"].toString()=="4 5 6");
        assert(utilityScript->getNatives().at("debris::init")(
            {VMValue(debris->name),VMValue("bad"),VMValue("4 5 6")}).toString().empty());
        assert(debris->fields["position"].toString()=="0 0 0");
        assert(providerEngine.deleteScriptObject(debris->name));
    }
    {
        const auto& natives=utilityScript->getNatives();
        auto chase=natives.find("gameconnection::chasecam");
        auto los=natives.find("gameconnection::sendlostarget");
        assert(chase!=natives.end()&&los!=natives.end());
        assert(los->second({VMValue("ServerConnection")}).toInt()==0);
        assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==0);
        Game* previousGame=Engine::instance().g;
        {
            Game chaseProbe;
            Engine::instance().g=&chaseProbe;
            assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==1);
            assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==0);
            assert(chase->second({VMValue("ServerConnection"),VMValue(0)}).toInt()==0);
            assert(chase->second({VMValue("ServerConnection"),VMValue(3)}).toInt()==1);
            assert(chase->second({VMValue("ServerConnection"),VMValue(-1)}).toInt()==0);
            Engine::instance().g=previousGame;
        }
    }
    {
        uint16_t port=0;
        const int listener=createLoopbackListener(port);
        std::thread server([listener] {
            const int client=::accept(listener,nullptr,nullptr);
            assert(client>=0);
            char request[32]{};
            const ssize_t received=::recv(client,request,sizeof(request),0);
            assert(received==4&&std::string(request,4)=="ping");
            assert(::send(client,"pong\n",5,0)==5);
            ::close(client);
            ::close(listener);
        });
        utilityScript->execute(
            "function TCPNativeParity::onLine(%this,%line) { $tcpNativeLine = %line; }"
            "function TCPNativeParity::onDisconnect(%this) { $tcpNativeDisconnected = 1; }"
            "new TCPObject(TCPNativeParity) {};");
        const auto& natives=utilityScript->getNatives();
        const std::string address="localhost:"+std::to_string(port);
        natives.at("tcpobject::connect")({VMValue("TCPNativeParity"),VMValue(address)});
        natives.at("tcpobject::send")({VMValue("TCPNativeParity"),VMValue("ping")});
        // Generous deadline: under parallel ctest load the server thread can take well over 500ms to be scheduled.
        for (int i=0;i<1000&&utilityScript->getGlobal("$tcpNativeLine").toString()!="pong";++i) {
            providerEngine.processNetworkObjects();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(utilityScript->getGlobal("$tcpNativeLine").toString()=="pong");
        natives.at("tcpobject::disconnect")({VMValue("TCPNativeParity")});
        assert(utilityScript->getGlobal("$tcpNativeDisconnected").toInt()==1);
        server.join();
        assert(providerEngine.deleteScriptObject("TCPNativeParity"));
    }
    {
        uint16_t port=0;
        const int reserved=createLoopbackListener(port);
        ::close(reserved);
        utilityScript->execute(
            "function TCPListenNative::onLine(%this,%line) { $tcpListenNativeLine = %line; TCPListenNative.send(\"ack\"); }"
            "new TCPObject(TCPListenNative) {};");
        const auto& natives=utilityScript->getNatives();
        natives.at("tcpobject::listen")({VMValue("TCPListenNative"),VMValue(port)});
        std::thread client([port] {
            const int fd=::socket(AF_INET,SOCK_STREAM,0);
            assert(fd>=0);
            timeval timeout{2,0};
            assert(::setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout))==0);
            sockaddr_in address{}; address.sin_family=AF_INET;
            address.sin_addr.s_addr=htonl(INADDR_LOOPBACK); address.sin_port=htons(port);
            assert(::connect(fd,(sockaddr*)&address,sizeof(address))==0);
            assert(::send(fd,"hello\n",6,0)==6);
            char response[16]{};
            const ssize_t received=::recv(fd,response,sizeof(response),0);
            assert(received>=3&&std::string(response,3)=="ack");
            ::close(fd);
        });
        for (int i=0;i<200&&utilityScript->getGlobal("$tcpListenNativeLine").toString()!="hello";++i) {
            providerEngine.processNetworkObjects();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        client.join();
        assert(utilityScript->getGlobal("$tcpListenNativeLine").toString()=="hello");
        natives.at("tcpobject::disconnect")({VMValue("TCPListenNative")});
        assert(providerEngine.deleteScriptObject("TCPListenNative"));
    }
    {
        uint16_t port=0;
        const int listener=createLoopbackListener(port);
        std::thread server([listener] {
            const int client=::accept(listener,nullptr,nullptr);
            assert(client>=0);
            char request[2048];
            (void)::recv(client,request,sizeof(request),0);
            constexpr char response[]="HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
            size_t sent=0;
            while (sent<sizeof(response)-1) {
                const ssize_t amount=::send(client,response+sent,sizeof(response)-1-sent,0);
                assert(amount>0); sent+=(size_t)amount;
            }
            ::close(client); ::close(listener);
        });
        utilityScript->execute(
            "function HTTPNativeParity::onConnected(%this) { $httpNativeConnected = 1; }"
            "function HTTPNativeParity::onLine(%this,%line) { if (!$httpNativeLineCount) $httpNativeFirstLine = %line; $httpNativeLineCount++; $httpNativeLastLine = %line; }"
            "function HTTPNativeParity::onDisconnect(%this) { $httpNativeDisconnected = 1; }"
            "new HTTPObject(HTTPNativeParity) {};");
        const std::string address="127.0.0.1:"+std::to_string(port);
        utilityScript->getNatives().at("httpobject::get")(
            {VMValue("HTTPNativeParity"),VMValue(address),VMValue("/probe")});
        server.join();
        for (int i=0;i<200&&utilityScript->getGlobal("$httpNativeDisconnected").toInt()==0;++i) {
            providerEngine.processNetworkObjects();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(utilityScript->getGlobal("$httpNativeLastLine").toString()=="hello");
        assert(utilityScript->getGlobal("$httpNativeFirstLine").toString()=="hello");
        assert(utilityScript->getGlobal("$httpNativeLineCount").toInt()==1);
        assert(utilityScript->getGlobal("$httpNativeConnected").toInt()==1);
        assert(utilityScript->getGlobal("$httpNativeDisconnected").toInt()==1);
        assert(providerEngine.deleteScriptObject("HTTPNativeParity"));
    }
    {
        uint16_t port=0;
        const int listener=createLoopbackListener(port);
        std::thread server([listener] {
            const int client=::accept(listener,nullptr,nullptr);
            assert(client>=0);
            char request[2048];
            (void)::recv(client,request,sizeof(request),0);
            constexpr char response[]="HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\nposted";
            size_t sent=0;
            while (sent<sizeof(response)-1) {
                const ssize_t amount=::send(client,response+sent,sizeof(response)-1-sent,0);
                assert(amount>0); sent+=(size_t)amount;
            }
            ::close(client); ::close(listener);
        });
        utilityScript->execute(
            "$httpPostNativeLineCount = 0;"
            "function HTTPPostNativeParity::onConnected(%this) { $httpPostNativeConnected = 1; }"
            "function HTTPPostNativeParity::onLine(%this,%line) { if (!$httpPostNativeLineCount) $httpPostNativeFirstLine = %line; $httpPostNativeLineCount++; $httpPostNativeLastLine = %line; }"
            "function HTTPPostNativeParity::onDisconnect(%this) { $httpPostNativeDisconnected = 1; }"
            "new HTTPObject(HTTPPostNativeParity) {};");
        const std::string address="127.0.0.1:"+std::to_string(port);
        utilityScript->getNatives().at("httpobject::post")(
            {VMValue("HTTPPostNativeParity"),VMValue(address),VMValue("/submit"),VMValue("x=1"),VMValue("body")});
        server.join();
        for (int i=0;i<200&&utilityScript->getGlobal("$httpPostNativeDisconnected").toInt()==0;++i) {
            providerEngine.processNetworkObjects();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(utilityScript->getGlobal("$httpPostNativeLastLine").toString()=="posted");
        assert(utilityScript->getGlobal("$httpPostNativeFirstLine").toString()=="posted");
        assert(utilityScript->getGlobal("$httpPostNativeLineCount").toInt()==1);
        assert(utilityScript->getGlobal("$httpPostNativeConnected").toInt()==1);
        assert(utilityScript->getGlobal("$httpPostNativeDisconnected").toInt()==1);
        assert(providerEngine.deleteScriptObject("HTTPPostNativeParity"));
    }
    {
        auto* vector = new ScriptObject;
        vector->name = "MessageVectorNativeParity";
        vector->className = "MessageVector";
        providerEngine.addObject(vector);

        const auto& natives = utilityScript->getNatives();
        for (const char* name : {"terraineditor::attachterrain", "terraineditor::setbrushpos",
                                 "terraineditor::getbrushpos", "terraineditor::setbrushsize",
                                 "terraineditor::setbrushtype", "terraineditor::clearselection",
                                 "terraineditor::clearmodifiedflags", "terraineditor::getnumtextures",
                                 "terraineditor::gettexturename", "terraineditor::markemptysquares",
                                 "terraineditor::setaction", "terraineditor::getcurrentaction",
                                 "terraineditor::getnumactions", "terraineditor::getactionname",
                                 "terraineditor::processaction", "terraineditor::resetselweights",
                                 "terraineditor::buildmaterialmap", "terraineditor::setlonebasematerial",
                                 "terraineditor::pushbasematerialinfo", "terraineditor::popbasematerialinfo",
                                 "terraformer::setterraininfo", "terraformer::setshift",
                                 "terraformer::setcameraposition", "terraformer::getcameraposition",
                                 "terraformer::clearregister", "terraformer::generateseed",
                                 "terraformer::fbm", "terraformer::rigidmultifractal",
                                 "terraformer::canyon", "terraformer::scale", "terraformer::blend",
                                 "terraformer::smooth", "terraformer::filter", "terraformer::sinus",
                                 "terraformer::erodethermal", "terraformer::erodehydraulic",
                                 "terraformer::maskheight", "terraformer::maskslope",
                                 "terraformer::maskwater", "terraformer::mergemasks",
                                 "terraformer::turbulence", "terraformer::smoothridges",
                                 "terraformer::smoothwater", "terraformer::maskfbm",
                                 "terraformer::terraindata", "terraformer::terrainfile",
                                 "terraformer::setterrain", "terraformer::setmaterials",
                                 "terraformer::loadgreyscale",
                                 "terraformer::savegreyscale", "terraformer::saveheightfield",
                                 "terraformer::preview", "terraformer::previewscaled",
                                 "terraineditor::undo", "terraineditor::redo",
                                 "terraineditor::mirrorterrain", "fileobject::openforread",
                                 "fileobject::openforwrite", "fileobject::openforappend",
                                 "fileobject::iseof", "fileobject::readline", "fileobject::writeline",
                                 "fileobject::close", "worldeditor::redirectconsole",
                                 "terrainblock::save", "setenumcontent",
                                 "missionareaeditor::centerworld", "missionareaeditor::updateterrain",
                                 "creatortree::addgroup", "creatortree::additem",
                                 "creatortree::clear", "creatortree::filenamematch",
                                 "creatortree::getname", "creatortree::getparent",
                                 "creatortree::getselected", "creatortree::getvalue",
                                 "creatortree::isgroup", "interiorinstance::activatelight",
                                 "interiorinstance::deactivatelight", "interiorinstance::setdetaillevel",
                                 "interiorinstance::getnumdetaillevels",
                                 "waterblock::togglewireframe",
                                 "dbgfileview::open", "dbgfileview::getcurrentline",
                                 "dbgfileview::setcurrentline", "dbgfileview::findstring",
                                 "dbgfileview::setbreakposition", "dbgfileview::setbreak",
                                 "dbgfileview::removebreak", "dbgfileview::clearbreakpositions",
                                 "editmanager::setbookmark", "editmanager::gotobookmark",
                                 "guiinspector::inspect", "guiinspector::apply",
                                 "guieditctrl::toggle", "guieditctrl::justify",
                                  "edittsctrl::rendercircle", "edittsctrl::renderline",
                                  "edittsctrl::rendersphere", "edittsctrl::rendertriangle",
                                 "guiterrpreviewctrl::getorigin", "guiterrpreviewctrl::getroot",
                                 "guiterrpreviewctrl::getvalue", "guiterrpreviewctrl::reset",
                                 "guiterrpreviewctrl::setorigin", "guiterrpreviewctrl::setroot",
                                 "guiterrpreviewctrl::setvalue", "guiavibitmapctrl::play",
                                 "guiavibitmapctrl::setfilename", "guiavibitmapctrl::stop",
                                 "tcpobject::connect", "tcpobject::disconnect", "tcpobject::listen",
                                 "tcpobject::send", "httpobject::get", "httpobject::post",
                                 "hudinventory::addinventory",
                                 "hudinventory::clearall", "hudinventory::removeinventory",
                                 "hudinventory::setactiveinventory", "hudinventory::setamount",
                                 "hudinventory::setbackgroundbitmap", "hudinventory::sethighlightbitmap",
                                 "hudinventory::setinfiniteamountbitmap", "hudinventory::setinventorybitmap",
                                 "hudweapons::addweapon", "hudweapons::clearall", "hudweapons::removeweapon",
                                 "hudweapons::setactiveweapon", "hudweapons::setammo",
                                 "hudweapons::setbackgroundbitmap", "hudweapons::sethighlightbitmap",
                                 "hudweapons::setinfiniteammobitmap", "hudweapons::setweaponbitmap",
                                 "hudvehicleweapon::addweapon", "hudvehicleweapon::clearall",
                                 "hudvehicleweapon::removeweapon", "hudvehicleweapon::setactiveweapon",
                                  "hudvehicleweapon::setamount", "hudvehicleweapon::setbackgroundbitmap",
                                  "hudvehicleweapon::sethighlightbitmap", "hudvehicleweapon::setinfiniteamountbitmap",
                                  "hudvehicleweapon::setweaponbitmap", "shockwave::setinitialstate",
                                  "debris::init"})
        {
            assert(natives.find(name)!=natives.end());
        }
        auto call = [&natives](const char* name, std::vector<VMValue> args) {
            auto it = natives.find(name);
            assert(it != natives.end());
            return it->second(args);
        };
        auto* debris=new ScriptObject;
        debris->name="DebrisNativeProbe";
        debris->className="Debris";
        providerEngine.addObject(debris);
        assert(call("debris::init",{VMValue(debris->name),VMValue("1"),VMValue("2 3")}).toString().empty());
        assert(debris->fields["position"].toString()=="1 0 0"&&
               debris->fields["velocity"].toString()=="2 3 0");
        assert(providerEngine.deleteScriptObject(debris->name));
        auto* shockwave=new ScriptObject;
        shockwave->name="ShockwaveNativeProbe";
        shockwave->className="Shockwave";
        providerEngine.addObject(shockwave);
        call("shockwave::setinitialstate",{VMValue(shockwave->name),VMValue("1 2 3"),VMValue("0 3 4")});
        assert(shockwave->fields["pos"].toString()=="1 2 3");
        assert(shockwave->fields["normal"].toString()=="0 3 4"&&
               shockwave->fields["fade"].toFloat()==1.0f&&shockwave->fields["fog"].toFloat()==0.0f);
        assert(providerEngine.deleteScriptObject(shockwave->name));
        call("terraformer::setcameraposition",
             {VMValue("TerrainBuild"),VMValue(12.5),VMValue(-7.0),VMValue(3.25)});
        assert(call("terraformer::getcameraposition",{VMValue("TerrainBuild")}).toString()=="12.500000 -7.000000 3.250000");
        const int seed=call("terraformer::generateseed",{}).toInt();
        assert(seed>=0&&seed<=0x7fff);
        call("terraformer::setterraininfo",{VMValue("TerrainBuild"),VMValue(16),VMValue(2),
             VMValue(0),VMValue(100),VMValue(5)});
        call("terraformer::fbm",{VMValue("TerrainBuild"),VMValue("base"),VMValue(4),
             VMValue(0.5),VMValue("Normal"),VMValue(1234)});
        assert(call("terraformer::scale",{VMValue("TerrainBuild"),VMValue("base"),
             VMValue("scaled"),VMValue(0),VMValue(1)}).toInt()==1);
        assert(call("terraformer::setmaterials",{VMValue("TerrainBuild"),VMValue("scaled base"),
              VMValue("grass rock")}).toInt()==1);
        GuiRenderer terraformerPreviewGui;
        GuiRenderer* previousPreviewGui=Engine::instance().gui;
        Engine::instance().gui=&terraformerPreviewGui;
        utilityScript->execute("new GuiTerrPreviewCtrl(TerraformerPreviewParityProbe) {};");
        auto* terrainPreviewObject=providerEngine.findObject("TerraformerPreviewParityProbe");
        auto* terrainPreview=terraformerPreviewGui.soToGui("TerraformerPreviewParityProbe",nullptr);
        assert(terrainPreviewObject&&terrainPreview);
        assert(call("terraformer::preview",{VMValue("TerrainBuild"),VMValue(terrainPreviewObject->name),
                                              VMValue("base")}).toString().empty());
        assert(terrainPreview->terraformerPreview.width==16&&terrainPreview->terraformerPreview.height==16&&
               terrainPreview->fields["terraformerPreviewScaled"]=="0"&&
               terrainPreview->fields["terraformerPreviewSource"]=="base");
        assert(call("terraformer::previewscaled",{VMValue("TerrainBuild"),VMValue(terrainPreviewObject->name),
                                                    VMValue("base")}).toString().empty());
        assert(terrainPreview->fields["terraformerPreviewScaled"]=="1");
        assert(providerEngine.deleteScriptObject(terrainPreviewObject->name));
        Engine::instance().gui=previousPreviewGui;
        const std::string greyscaleSource="torch_terraformer_greyscale_source.png";
        const std::string greyscaleOutput="torch_terraformer_greyscale_output.png";
        const std::array<uint8_t,4> greyscalePixels={0,64,128,255};
        Engine::instance().fs().addPath(scratchTemplate.c_str());
        assert(stbi_write_png((scratch.path / greyscaleSource).string().c_str(),2,2,1,
                              greyscalePixels.data(),2));
        assert(call("terraformer::loadgreyscale",{VMValue("TerrainBuild"),VMValue("grey"),
                                                    VMValue(greyscaleSource)}).toInt()==1);
        assert(call("terraformer::savegreyscale",{VMValue("TerrainBuild"),VMValue("grey"),
                                                    VMValue(greyscaleOutput)}).toInt()==1);
        int greyWidth=0,greyHeight=0;
        unsigned char* greyOutput=stbi_load(greyscaleOutput.c_str(),&greyWidth,&greyHeight,nullptr,1);
        assert(greyOutput&&greyWidth==16&&greyHeight==16);
        assert(greyOutput[0]==0&&greyOutput[8]==64&&greyOutput[8*greyWidth]==128&&
               greyOutput[8*greyWidth+8]==255);
        stbi_image_free(greyOutput);
        std::filesystem::remove(scratch.path / greyscaleSource);
        std::remove(greyscaleOutput.c_str());
        assert(call("terraformer::blend",{VMValue("TerrainBuild"),VMValue("base"),
             VMValue("scaled"),VMValue("combined"),VMValue(0.5),VMValue("add")}).toInt()==1);
        assert(call("terraformer::smooth",{VMValue("TerrainBuild"),VMValue("combined"),
             VMValue("smoothed"),VMValue(0.5),VMValue(2)}).toInt()==1);
        const std::string terrainImage="torch_terraformer_test.png";
        assert(call("terraformer::savegreyscale",{VMValue("TerrainBuild"),VMValue("smoothed"),VMValue(terrainImage)}).toInt()==1);
        int imageWidth=0,imageHeight=0,imageChannels=0;
        unsigned char* image=stbi_load(terrainImage.c_str(),&imageWidth,&imageHeight,&imageChannels,1);
        assert(image&&imageWidth==16&&imageHeight==16);
        stbi_image_free(image);
        std::remove(terrainImage.c_str());
        for (const char* context : {"TerrainShiftFractional", "TerrainShiftInteger"})
            call("terraformer::setterraininfo",{VMValue(context),VMValue(16),VMValue(2),
                 VMValue(0),VMValue(100),VMValue(5)});
        call("terraformer::setshift",{VMValue("TerrainShiftFractional"),VMValue(1.8),VMValue(-1.2)});
        call("terraformer::setshift",{VMValue("TerrainShiftInteger"),VMValue(1),VMValue(-1)});
        call("terraformer::fbm",{VMValue("TerrainShiftFractional"),VMValue("height"),VMValue(4),
             VMValue(0.5),VMValue("Normal"),VMValue(7654)});
        call("terraformer::fbm",{VMValue("TerrainShiftInteger"),VMValue("height"),VMValue(4),
             VMValue(0.5),VMValue("Normal"),VMValue(7654)});
        const std::string fractionalShiftFile="torch_terraformer_fractional_shift.png";
        const std::string integerShiftFile="torch_terraformer_integer_shift.png";
        assert(call("terraformer::savegreyscale",{VMValue("TerrainShiftFractional"),VMValue("height"),
             VMValue(fractionalShiftFile)}).toInt()==1);
        assert(call("terraformer::savegreyscale",{VMValue("TerrainShiftInteger"),VMValue("height"),
             VMValue(integerShiftFile)}).toInt()==1);
        int fractionalWidth=0,fractionalHeight=0,integerWidth=0,integerHeight=0;
        unsigned char* fractionalImage=stbi_load(fractionalShiftFile.c_str(),&fractionalWidth,&fractionalHeight,nullptr,1);
        unsigned char* integerImage=stbi_load(integerShiftFile.c_str(),&integerWidth,&integerHeight,nullptr,1);
        assert(fractionalImage&&integerImage&&fractionalWidth==integerWidth&&fractionalHeight==integerHeight);
        assert(std::equal(fractionalImage,fractionalImage+(fractionalWidth*fractionalHeight),integerImage));
        stbi_image_free(fractionalImage);
        stbi_image_free(integerImage);
        std::remove(fractionalShiftFile.c_str());
        std::remove(integerShiftFile.c_str());
        call("terraformer::setterraininfo",{VMValue("HeightFieldFile"),VMValue(256),VMValue(1),
             VMValue(0),VMValue(100),VMValue(0)});
        call("terraformer::fbm",{VMValue("HeightFieldFile"),VMValue("height"),VMValue(3),
             VMValue(0.5),VMValue("Low"),VMValue(22)});
        const std::string heightFile="torch_terraformer_test.ter";
        assert(call("terraformer::saveheightfield",{VMValue("HeightFieldFile"),VMValue("height"),VMValue(heightFile)}).toInt()==1);
        std::ifstream heightInput(heightFile,std::ios::binary);
        std::vector<uint8_t> heightBytes((std::istreambuf_iterator<char>(heightInput)),{});
        assert(heightBytes.size()==1u+256u*256u*3u+8u);
        TerrainBlock roundTrip;
        roundTrip.collisionOnly=true;
        assert(roundTrip.load(heightBytes.data(),heightBytes.size(),false));
        assert(roundTrip.size==256&&roundTrip.heights.size()==256u*256u);
        Engine::instance().fs().addPath(std::filesystem::current_path().c_str());
        assert(call("terraformer::terrainfile",{VMValue("HeightFieldFile"),VMValue("fileRegister"),
                                                  VMValue(heightFile)}).toInt()==1);
        assert(call("terraformer::terrainfile",{VMValue("HeightFieldFile"),VMValue("missingRegister"),
                                                  VMValue("torch_missing_heightfield.ter")}).toInt()==0);
        std::remove(heightFile.c_str());
        const std::string nativeTerrainFile="torch_terrain_block_save.ter";
        assert(roundTrip.saveToFile(nativeTerrainFile));
        std::ifstream nativeTerrainInput(nativeTerrainFile,std::ios::binary);
        std::vector<uint8_t> nativeTerrainBytes((std::istreambuf_iterator<char>(nativeTerrainInput)),{});
        assert(nativeTerrainBytes==heightBytes);
        TerrainBlock secondRoundTrip;
        secondRoundTrip.collisionOnly=true;
        assert(secondRoundTrip.load(nativeTerrainBytes.data(),nativeTerrainBytes.size(),false));
        assert(secondRoundTrip.heights==roundTrip.heights);
        std::remove(nativeTerrainFile.c_str());
        assert(call("terraformer::erodethermal",{VMValue("TerrainBuild"),VMValue("base"),
             VMValue("thermal"),VMValue(0.05),VMValue(0.2),VMValue(1)}).toInt()==1);
        assert(call("terraformer::maskheight",{VMValue("TerrainBuild"),VMValue("scaled"),
             VMValue("heightMask"),VMValue("0.2 0.8"),VMValue(0),VMValue("")}).toInt()==1);
        assert(call("terraformer::maskfbm",{VMValue("TerrainBuild"),VMValue("fbmMask"),VMValue(3),
             VMValue(0.5),VMValue(99),VMValue("1 1 1 1 1 1 1 1 1"),VMValue(0),VMValue("")}).toString().empty());
        assert(call("terraformer::mergemasks",{VMValue("TerrainBuild"),
              VMValue("heightMask"),VMValue("mergedMask")}).toInt()==1);
        assert(call("terraformer::mergemasks",{VMValue("TerrainBuild"),
              VMValue("heightMask fbmMask"),VMValue("combinedMask")}).toInt()==1);
        assert(TerrainRegisters::octavesFromDetail("Very Low")==1);
        assert(TerrainRegisters::octavesFromDetail("Low")==2);
        assert(TerrainRegisters::octavesFromDetail("Normal")==3);
        assert(TerrainRegisters::octavesFromDetail("High")==4);
        assert(TerrainRegisters::octavesFromDetail("Very High")==5);
        assert(TerrainRegisters::octavesFromDetail("4")==3);
        TerrainRegisters::Context gridA,gridB;
        assert(gridA.setInfo(8,1,0,1,0)&&gridB.setInfo(8,1,0,1,0));
        TerrainRegisters::Context smoothKernel;
        assert(smoothKernel.setInfo(5,1,0,1,0));
        smoothKernel.ensure("impulse").samples.assign(25,0.0f);
        smoothKernel.ensure("impulse").at(2,2)=1.0f;
        assert(smoothKernel.smooth("impulse","smoothed",1.0f,1));
        const auto* smoothedImpulse=smoothKernel.find("smoothed");
        assert(smoothedImpulse&&smoothedImpulse->at(2,2)==0.0f);
        assert(std::fabs(smoothedImpulse->at(2,1)-1.0f/6.0f)<1e-6f&&
               std::fabs(smoothedImpulse->at(1,1)-1.0f/12.0f)<1e-6f);
        TerrainRegisters::Context wrappedSmooth;
        assert(wrappedSmooth.setInfo(5,1,0,1,0));
        wrappedSmooth.ensure("edgeImpulse").samples.assign(25,0.0f);
        wrappedSmooth.ensure("edgeImpulse").at(0,0)=1.0f;
        assert(wrappedSmooth.smooth("edgeImpulse","edgeSmoothed",1.0f,1));
        assert(std::fabs(wrappedSmooth.find("edgeSmoothed")->at(4,0)-1.0f/6.0f)<1e-6f&&
               std::fabs(wrappedSmooth.find("edgeSmoothed")->at(4,4)-1.0f/12.0f)<1e-6f);
        TerrainRegisters::Context waterSmooth;
        assert(waterSmooth.setInfo(5,1,0,1,50));
        waterSmooth.ensure("waterImpulse").samples.assign(25,0.0f);
        waterSmooth.ensure("waterImpulse").at(2,2)=0.6f;
        assert(waterSmooth.smoothWater("waterImpulse","waterSmoothed",1.0f,1));
        const auto* waterResult=waterSmooth.find("waterSmoothed");
        assert(waterResult&&std::fabs(waterResult->at(2,2)-0.6f)<1e-6f&&
               std::fabs(waterResult->at(2,1)-0.1f)<1e-6f&&
               std::fabs(waterResult->at(1,1)-0.05f)<1e-6f);
        TerrainRegisters::Context ridgeSmooth;
        assert(ridgeSmooth.setInfo(5,1,0,1,50));
        ridgeSmooth.ensure("ridgeImpulse").samples.assign(25,0.5f);
        ridgeSmooth.ensure("ridgeImpulse").at(2,2)=0.55f;
        ridgeSmooth.ensure("ridgeImpulse").at(0,0)=1.0f;
        assert(ridgeSmooth.smoothRidges("ridgeImpulse","ridgeSmoothed",1.0f,1));
        assert(std::fabs(ridgeSmooth.find("ridgeSmoothed")->at(2,2)-0.55f)<1e-6f);
        ridgeSmooth.ensure("ridgeImpulse").samples.assign(25,0.0f);
        ridgeSmooth.ensure("ridgeImpulse").at(2,2)=0.8f;
        assert(ridgeSmooth.smoothRidges("ridgeImpulse","ridgeSmoothed",1.0f,1));
        assert(ridgeSmooth.find("ridgeSmoothed")->at(2,2)==0.0f&&
               ridgeSmooth.find("ridgeSmoothed")->at(2,1)==0.0f);
        TerrainRegisters::Context terrainInfo;
        assert(terrainInfo.setInfo(4,2,-10.0f,40.0f,35.0f));
        assert(terrainInfo.width==4&&terrainInfo.height==4&&terrainInfo.tileSize==2&&
               terrainInfo.minHeight==-10.0f&&terrainInfo.heightRange==40.0f&&terrainInfo.waterPercent==35.0f);
        terrainInfo.ensure("resizeProbe").samples[0]=0.75f;
        assert(terrainInfo.setInfo(2,1,0.0f,20.0f,120.0f));
        assert(terrainInfo.width==2&&terrainInfo.tileSize==1&&terrainInfo.waterPercent==100.0f&&
               terrainInfo.find("resizeProbe")->samples.size()==4);
        TerrainRegisters::Context sinusForward,sinusRepeat;
        assert(sinusForward.setInfo(8,1,0,1,0)&&sinusRepeat.setInfo(8,1,0,1,0));
        assert(sinusForward.fillSinus("sinus",{0,1},12345)&&sinusRepeat.fillSinus("sinus",{0,1},12345));
        assert(sinusForward.find("sinus")->samples==sinusRepeat.find("sinus")->samples);
        assert(std::any_of(sinusForward.find("sinus")->samples.begin(),sinusForward.find("sinus")->samples.end(),
                           [](float value) { return std::fabs(value)>1e-4f; }));
        assert(gridA.fillFBm("same",3,0.55f,4,9876));
        assert(gridB.fillFBm("same",3,0.55f,4,9876));
        assert(gridA.find("same")->samples==gridB.find("same")->samples);
        const auto [fbmMin,fbmMax]=std::minmax_element(gridA.find("same")->samples.begin(),
                                                       gridA.find("same")->samples.end());
        assert(*fbmMin<*fbmMax&&std::all_of(gridA.find("same")->samples.begin(),
                                            gridA.find("same")->samples.end(),
                                            [](float value) { return std::isfinite(value); }));
        TerrainRegisters::Context rigidA,rigidB,canyonA,canyonB;
        assert(rigidA.setInfo(8,1,0,1,0)&&rigidB.setInfo(8,1,0,1,0));
        assert(rigidA.fillRigid("ridge",3,0.55f,4,9876)&&rigidB.fillRigid("ridge",3,0.55f,4,9876));
        assert(rigidA.find("ridge")->samples==rigidB.find("ridge")->samples&&
               rigidA.find("ridge")->samples!=gridA.find("same")->samples);
        assert(canyonA.setInfo(8,1,0,1,0)&&canyonB.setInfo(8,1,0,1,0));
        assert(canyonA.fillCanyon("canyon",4,0.3f,7654)&&canyonB.fillCanyon("canyon",4,0.3f,7654));
        assert(canyonA.find("canyon")->samples==canyonB.find("canyon")->samples);
        assert(gridA.turbulence("same","unchanged",0.0f,8.0f)&&
               gridA.find("unchanged")->samples==gridA.find("same")->samples);
        assert(gridA.turbulence("same","warped",1.0f,8.0f));
        assert(gridA.find("warped")->samples!=gridA.find("same")->samples);
        TerrainRegisters::Context maskMerge;
        assert(maskMerge.setInfo(2,1,0,1,0));
        maskMerge.ensure("left").samples={0.25f,0.8f,0.0f,1.0f};
        maskMerge.ensure("right").samples={0.5f,0.5f,1.0f,0.25f};
        assert(maskMerge.mergeMasks({"left","right"},"product"));
        assert(maskMerge.find("product")->samples==std::vector<float>({0.125f,0.4f,0.0f,0.25f}));
        maskMerge.ensure("blendA").samples={0.25f,0.8f,0.25f,0.8f};
        maskMerge.ensure("blendB").samples={0.5f,0.4f,0.5f,0.4f};
        assert(maskMerge.blend("blendA","blendB","blendAdd",0.5f,0));
        assert(maskMerge.find("blendAdd")->samples==std::vector<float>({1.0f,1.0f,1.0f,1.0f}));
        assert(maskMerge.blend("blendA","blendB","blendSubtract",0.5f,1));
        assert(maskMerge.find("blendSubtract")->samples==std::vector<float>({-1.0f,1.0f,-1.0f,1.0f}));
        assert(maskMerge.blend("blendA","blendB","blendMax",0.5f,2));
        assert(maskMerge.find("blendMax")->samples==std::vector<float>({1.0f,1.0f,1.0f,1.0f}));
        assert(maskMerge.blend("blendA","blendB","blendMin",0.5f,3));
        assert(maskMerge.find("blendMin")->samples==std::vector<float>({1.0f,1.0f,1.0f,1.0f}));
        assert(maskMerge.blend("blendA","blendB","blendMultiply",0.5f,4));
        const std::vector<float> expectedBlendMultiply={0.0f,0.0f,0.0f,0.0f};
        for (size_t i=0;i<expectedBlendMultiply.size();++i)
            assert(std::fabs(maskMerge.find("blendMultiply")->samples[i]-expectedBlendMultiply[i])<1e-6f);
        maskMerge.ensure("heightSource").samples={0.0f,0.2f,0.4f,0.6f};
        assert(maskMerge.maskHeight("heightSource","heightResponse",{0,0.2f,0.4f,0.6f,0.8f,1}));
        const std::vector<float> normalizedHeightResponse={0.0f,1.0f/3.0f,2.0f/3.0f,1.0f};
        for (size_t i=0;i<normalizedHeightResponse.size();++i)
            assert(std::fabs(maskMerge.find("heightResponse")->samples[i]-normalizedHeightResponse[i])<1e-6f);
        assert(maskMerge.filter("heightSource","filteredIdentity",{0,1.0f/6,2.0f/6,0.5f,4.0f/6,5.0f/6,1}));
        for (size_t i=0;i<4;++i)
            assert(std::fabs(maskMerge.find("filteredIdentity")->samples[i]-
                             maskMerge.find("heightSource")->samples[i])<1e-6f);
        maskMerge.ensure("offsetSource").samples={2.0f,4.0f,6.0f,4.0f};
        assert(maskMerge.filter("offsetSource","offsetFiltered",{0,1.0f/6,2.0f/6,0.5f,
                                                                  4.0f/6,5.0f/6,1}));
        assert(maskMerge.find("offsetFiltered")->samples==std::vector<float>({2.0f,5.0f,8.0f,5.0f}));
        assert(std::fabs(TerrainRegisters::Context::sampleFilter({0,0,1,0},0.5f)-0.5625f)<1e-6f);
        assert(TerrainRegisters::Context::sampleFilter({0.75f},0.4f)==0.0f);
        TerrainRegisters::Context slopeMask;
        assert(slopeMask.setInfo(3,1,0,1,0));
        slopeMask.ensure("plane").samples={0.0f,0.5f,1.0f,0.0f,0.5f,1.0f,0.0f,0.5f,1.0f};
        assert(slopeMask.maskSlope("plane","slope",{0,1}));
        const float edgeSlope=std::pow(std::atan2(1.0f,1.0f)*(2.0f/(float)M_PI),1.5f);
        const float interiorSlope=std::pow(std::atan2(0.5f,1.0f)*(2.0f/(float)M_PI),1.5f);
        for (int y=0;y<3;++y) {
            assert(std::fabs(slopeMask.find("slope")->at(0,y)-edgeSlope)<1e-6f);
            assert(std::fabs(slopeMask.find("slope")->at(1,y)-interiorSlope)<1e-6f);
            assert(std::fabs(slopeMask.find("slope")->at(2,y)-edgeSlope)<1e-6f);
        }
        TerrainRegisters::Context waterMask;
        assert(waterMask.setInfo(2,1,0,1,50));
        waterMask.ensure("height").samples={0.0f,0.25f,0.5f,0.75f};
        assert(waterMask.maskWater("height","water"));
        assert(waterMask.find("water")->samples==std::vector<float>({1.0f,1.0f,0.0f,0.0f}));
        assert(maskMerge.scale("heightSource","scaledRange",-1.0f,1.0f));
        const auto* scaledRange=maskMerge.find("scaledRange");
        assert(scaledRange&&std::fabs(scaledRange->samples.front()+1.0f)<1e-6f&&
               std::fabs(scaledRange->samples.back()-1.0f)<1e-6f);
        maskMerge.ensure("constant").samples.assign(4,2.0f);
        assert(maskMerge.scale("constant","constantScaled",10.0f,20.0f));
        assert(maskMerge.find("constantScaled")&&
               std::all_of(maskMerge.find("constantScaled")->samples.begin(),
                           maskMerge.find("constantScaled")->samples.end(),
                           [](float value) { return std::isnan(value); }));
        assert(maskMerge.mergeMasks({},"empty"));
        assert(maskMerge.find("empty")->samples==std::vector<float>(4,0.0f));
        TerrainRegisters::Context materialRegisters;
        assert(materialRegisters.setInfo(2,1,0,1,0));
        materialRegisters.ensure("soil");
        materialRegisters.ensure("stone");
        assert(materialRegisters.setMaterials({"soil","stone"},{"terrain/soil","terrain/stone"}));
        assert(materialRegisters.materialSources==std::vector<std::string>({"soil","stone"})&&
               materialRegisters.materialNames==std::vector<std::string>({"terrain/soil","terrain/stone"}));
        assert(!materialRegisters.setMaterials({"soil"},{"terrain/soil","terrain/stone"}));
        materialRegisters.clear("soil");
        assert(materialRegisters.materialSources==std::vector<std::string>({"stone"})&&
               materialRegisters.materialNames==std::vector<std::string>({"terrain/stone"})&&
               materialRegisters.find("soil")->samples==std::vector<float>(4,0.0f));
        TerrainRegisters::Context erosion;
        assert(erosion.setInfo(4,1,0,100,0));
        erosion.ensure("ridge").samples.assign(16,0.0f);
        erosion.ensure("ridge").at(1,1)=1.0f;
        assert(erosion.erodeThermal("ridge","thermal",30.0f,80.0f,1));
        assert(erosion.find("thermal")->samples!=erosion.find("ridge")->samples);
        const float thermalTalus=std::tan(0.2f*(float)M_PI/180.0f)/100.0f;
        const float thermalAmount=0.1f*(1.0f-thermalTalus);
        assert(std::fabs(erosion.find("thermal")->at(1,1)-(1.0f-4.0f*thermalAmount))<1e-6f&&
               std::fabs(erosion.find("thermal")->at(0,0)-thermalAmount*0.2f)<1e-6f);
        assert(erosion.setInfo(2,1,0,100,0));
        erosion.ensure("ridge").samples={1.0f,0.0f,0.0f,0.0f};
        assert(erosion.erodeHydraulic("ridge","hydraulic",1,{0,1.0f/6,2.0f/6,0.5f,4.0f/6,5.0f/6,1}));
        assert(erosion.find("hydraulic")->samples==erosion.find("ridge")->samples);
        erosion.ensure("hydraulicSource").samples={0.8f,1.0f,0.0f,0.0f};
        assert(erosion.erodeHydraulic("hydraulicSource","hydraulicMoved",1,{}));
        assert(std::fabs(erosion.find("hydraulicMoved")->samples[0]-0.784f)<1e-6f&&
               std::fabs(erosion.find("hydraulicMoved")->samples[3]-0.016f)<1e-6f);
        std::vector<float> editedHeights(25,10.0f);
        assert(TerrainRegisters::applyHeightBrush(editedHeights,5,"raiseHeight",2,2,2,2,3,"box"));
        assert(editedHeights[12]==13.0f&&editedHeights[0]==10.0f);
        assert(!TerrainRegisters::applyHeightBrush(editedHeights,5,"unknown",2,2,2,2,3,"box"));
        std::vector<uint8_t> materials0,materials1;
        assert(TerrainRegisters::paintMaterialBrush(materials0,materials1,4,1,1,1,2,2,1,"box"));
        assert(materials0[(1u*4u+1u)*4u+1u]==255);
        assert(materials0[(1u*4u+1u)*4u]==0);
        std::vector<float> mirrorHeights(16);
        for (size_t i=0;i<mirrorHeights.size();++i) mirrorHeights[i]=(float)i;
        std::vector<uint8_t> noSquares,mirrorMaterials0,mirrorMaterials1;
        assert(TerrainRegisters::mirrorTerrainOctant(mirrorHeights,noSquares,mirrorMaterials0,mirrorMaterials1,4,6));
        assert(mirrorHeights[0]==12.0f&&mirrorHeights[12]==0.0f);
        const std::string fileName="torch_file_object_test.txt";
        assert(call("fileobject::openforwrite",{VMValue("FileObjectParity"),VMValue("../outside.txt")}).toInt()==0);
        assert(call("fileobject::openforwrite",{VMValue("FileObjectParity"),VMValue(fileName)}).toInt()==1);
        call("fileobject::writeline",{VMValue("FileObjectParity"),VMValue("first line")});
        call("fileobject::writeline",{VMValue("FileObjectParity"),VMValue("second line")});
        call("fileobject::close",{VMValue("FileObjectParity")});
        assert(call("fileobject::openforappend",{VMValue("FileObjectParity"),VMValue(fileName)}).toInt()==1);
        call("fileobject::writeline",{VMValue("FileObjectParity"),VMValue("third line")});
        call("fileobject::close",{VMValue("FileObjectParity")});
        std::ifstream writtenFile(fileName,std::ios::binary);
        const std::string writtenBytes((std::istreambuf_iterator<char>(writtenFile)),{});
        assert(writtenBytes=="first line\r\nsecond line\r\nthird line\r\n");
        assert(call("fileobject::openforread",{VMValue("FileObjectParity"),VMValue(fileName)}).toInt()==1);
        assert(call("fileobject::iseof",{VMValue("FileObjectParity")}).toInt()==0);
        assert(call("fileobject::readline",{VMValue("FileObjectParity")}).toString()=="first line");
        assert(call("fileobject::readline",{VMValue("FileObjectParity")}).toString()=="second line");
        assert(call("fileobject::readline",{VMValue("FileObjectParity")}).toString()=="third line");
        assert(call("fileobject::iseof",{VMValue("FileObjectParity")}).toInt()==1);
        call("fileobject::close",{VMValue("FileObjectParity")});
        std::remove(fileName.c_str());
        const std::string crFileName="torch_file_object_cr_test.txt";
        { std::ofstream crFile(crFileName,std::ios::binary); crFile<<"one\rtwo\r\nthree\n"; }
        assert(call("fileobject::openforread",{VMValue("FileObjectParity"),VMValue(crFileName)}).toInt()==1);
        assert(call("fileobject::readline",{VMValue("FileObjectParity")}).toString()=="one");
        assert(call("fileobject::readline",{VMValue("FileObjectParity")}).toString()=="two");
        assert(call("fileobject::readline",{VMValue("FileObjectParity")}).toString()=="three");
        assert(call("fileobject::iseof",{VMValue("FileObjectParity")}).toInt()==1);
        call("fileobject::close",{VMValue("FileObjectParity")});
        std::remove(crFileName.c_str());
        assert(call("messagevector::pushbackline",
                    {VMValue(vector->name), VMValue("first"), VMValue(10)}).toString().empty());
        assert(call("messagevector::insertline",
                    {VMValue(vector->name), VMValue(0), VMValue("front"), VMValue(20)}).toInt() == 1);
        assert(call("messagevector::getlineindexbytag",
                    {VMValue(vector->name), VMValue(10)}).toInt() == 1);
        assert(call("messagevector::getlineindexbytag",
                    {VMValue(vector->name), VMValue(99)}).toInt() == -1);
        assert(call("messagevector::getlinetextbytag",
                    {VMValue(vector->name), VMValue(20)}).toString() == "front");
        assert(call("messagevector::getlinetag",
                    {VMValue(vector->name), VMValue(0)}).toInt() == 20);
        assert(call("messagevector::deleteline",
                    {VMValue(vector->name), VMValue(0)}).toInt() == 1);
        assert(call("messagevector::getlinetext",
                    {VMValue(vector->name), VMValue(0)}).toString() == "first");
        assert(call("messagevector::pushfrontline",
                    {VMValue(vector->name), VMValue("new front"), VMValue(30)}).toString().empty());
        assert(call("messagevector::popbackline", {VMValue(vector->name)}).toInt() == 1);
        assert(call("messagevector::getnumlines", {VMValue(vector->name)}).toInt() == 1);
        assert(call("messagevector::insertline",
                    {VMValue(vector->name), VMValue(-1), VMValue("invalid")}).toInt() == 0);
        assert(call("messagevector::popfrontline",{VMValue(vector->name)}).toInt()==1);
        assert(call("messagevector::popfrontline",{VMValue(vector->name)}).toInt()==0);
        assert(call("messagevector::popbackline",{VMValue(vector->name)}).toInt()==0);
        assert(call("messagevector::pushbackline",{VMValue(vector->name),VMValue("clear me")}).toString().empty());
        assert(call("messagevector::clear",{VMValue(vector->name)}).toString().empty());
        assert(call("messagevector::getnumlines",{VMValue(vector->name)}).toInt()==0);
        vector->internals["__lineCount"] = VMValue(1);
        vector->internals["__line0"] = VMValue("message line");
        vector->internals["__lineTag0"] = VMValue(37);
        assert(natives.at("messagevector::getlinetext")(
                   {VMValue(vector->name), VMValue(0)}).toString() == "message line");
        assert(natives.at("messagevector::getlinetag")(
                   {VMValue(vector->name), VMValue(0)}).toInt() == 37);
        assert(natives.at("messagevector::getlinetext")(
                   {VMValue(vector->name), VMValue(1)}).toString().empty());
        assert(natives.at("messagevector::getlinetag")(
                   {VMValue(vector->name), VMValue(1)}).toInt() == 0);
    }
    {
        utilityScript->execute(
            "new GuiTextListCtrl(ListParityProbe) {};"
            "new GuiPopUpMenuCtrl(PopupParityProbe) {};"
            "new ShellTabGroupCtrl(TabParityProbe) {};"
            "new CreatorTree(CreatorTreeParityProbe) {};"
            "new GuiMessageVectorCtrl(MessageVectorControlProbe) {};"
            "new GuiMLTextCtrl(MLTextParityProbe) {};"
            "new DbgFileView(DebugFileViewParityProbe) {};"
            "new GuiAviBitmapCtrl(AviParityProbe) {};"
            "new DebugView(DebugViewParityProbe) {};"
            "new GuiScrollCtrl(ScrollParityProbe) {};"
            "new GuiBitmapCtrl(BitmapParityProbe) {};"
            "new HudInventory(HudInventoryParityProbe) {};"
            "new HudWeapons(HudWeaponsParityProbe) {};"
            "new HudVehicleWeapon(HudVehicleWeaponParityProbe) {};"
            "new HudNavDisplay(HudNavDisplayParityProbe) {};"
            "new GuiEmailBrowser(EmailParityProbe) {};"
            "new GuiDTSView(DTSViewParityProbe) { shapeFile = \"turret_base_large.dts\"; };"
            "new EditTSCtrl(EditPrimitiveParityProbe) { consoleFrameColor = \"255 0 0\"; };"
            "new GuiFilterCtrl(FilterParityProbe) { controlPoints = \"5\"; };"
            "new GuiFilterCtrl(FilterDefaultProbe) {};"
            "new GuiVoteCtrl(VoteParityProbe) {};"
            "new GuiChunkedBitmapCtrl(ChunkedBitmapParityProbe) {};"
            "new ShellFancyArray(ShellArrayParityProbe) {};"
            "new ShellFancyTextList(FancyTextParityProbe) {};"
            "new GuiEditCtrl(EditorControlParityProbe) {};"
            "new GuiControl(EditorControlParentProbe) {};"
            "new GuiControl(EditorControlFirstProbe) {};"
            "new GuiControl(EditorControlSecondProbe) {};"
            "new GuiFrameSetCtrl(FrameSetConstraintProbe) { extent = \"100 50\"; columns = \"0 60\"; rows = \"0 30\"; borderWidth = \"4\"; frameMinExtent0 = \"10 10\"; frameMinExtent1 = \"10 10\"; frameMinExtent2 = \"10 10\"; frameMinExtent3 = \"10 10\";"
            " new GuiControl(FrameConstraintCell0) {}; new GuiControl(FrameConstraintCell1) {};"
            " new GuiControl(FrameConstraintCell2) {}; new GuiControl(FrameConstraintCell3) {}; };"
            "new SimObject(EnumParityProbe) { colors = \"red green blue\"; numericEnum = \"zero=0 twentytwo=22\"; };");
        GuiRenderer gui;
        GuiRenderer* previousGui=Engine::instance().gui;
        Engine::instance().gui=&gui;
        auto* dtsArchive=new Vl2Archive;
        assert(dtsArchive->open(shapesPath.c_str()));
        Engine::instance().fs().addArchive(dtsArchive);
        auto invoke=[utilityScript](const std::string& object,const std::string& method,
                                    const std::vector<VMValue>& args=std::vector<VMValue>{}) {
            VMValue result;
            assert(utilityScript->callObjectMethod(object,method,args,&result));
            return result;
        };
        utilityScript->execute("new WorldEditor(WorldEditorCentroidProbe) {};"
                                "datablock PlayerData(WorldCentroidData) { boxSize = \"2 4 6\"; };"
                                "new Player(WorldCentroidPlayer) { dataBlock = WorldCentroidData; position = \"10 20 30\"; };"
                                "new Camera(WorldCentroidCamera) { position = \"4 5 6\"; };");
        assert(invoke("WorldEditorCentroidProbe","canPasteSelection").toInt()==0);
        invoke("WorldEditorCentroidProbe","addUndoState");
        invoke("WorldEditorCentroidProbe","undo");
        invoke("WorldEditorCentroidProbe","redo");
        invoke("WorldEditorCentroidProbe","selectObject",{VMValue("WorldCentroidPlayer")});
        invoke("WorldEditorCentroidProbe","selectObject",{VMValue("WorldCentroidCamera")});
        invoke("WorldEditorCentroidProbe","copySelection");
        assert(invoke("WorldEditorCentroidProbe","canPasteSelection").toInt()==
               (Engine::instance().hasGame()?1:0));
        const std::string editorCentroid=invoke("WorldEditorCentroidProbe","getSelectionCentroid").toString();
        float editorCentroidX=0,editorCentroidY=0,editorCentroidZ=0;
        assert(std::sscanf(editorCentroid.c_str(),"%f %f %f",&editorCentroidX,&editorCentroidY,&editorCentroidZ)==3);
        assert(std::fabs(editorCentroidX-7.5f)<1e-4f&&std::fabs(editorCentroidY-13.5f)<1e-4f&&
               std::fabs(editorCentroidZ-21.0f)<1e-4f);
        const int centroidPlayerId=providerEngine.objectId(providerEngine.findObject("WorldCentroidPlayer"));
        const int centroidCameraId=providerEngine.objectId(providerEngine.findObject("WorldCentroidCamera"));
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==2);
        assert(invoke("WorldEditorCentroidProbe","getSelectedObject",{VMValue(0)}).toInt()==centroidPlayerId);
        assert(invoke("WorldEditorCentroidProbe","getSelectedObject",{VMValue(1)}).toInt()==centroidCameraId);
        assert(invoke("WorldEditorCentroidProbe","getSelectedObject",{VMValue(-1)}).toInt()==-1);
        utilityScript->execute("new SimObject(WorldCentroidNonScene) {};");
        invoke("WorldEditorCentroidProbe","selectObject",{VMValue("WorldCentroidNonScene")});
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==2);
        invoke("WorldEditorCentroidProbe","unselectObject",{VMValue("WorldCentroidCamera")});
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==1);
        invoke("WorldEditorCentroidProbe","lockSelection",{VMValue(1)});
        invoke("WorldEditorCentroidProbe","clearSelection");
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==1);
        invoke("WorldEditorCentroidProbe","lockSelection",{VMValue(0)});
        invoke("WorldEditorCentroidProbe","clearSelection");
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==0);
        invoke("WorldEditorCentroidProbe","ignoreObjClass",{VMValue("Camera")});
        invoke("WorldEditorCentroidProbe","selectObject",{VMValue("WorldCentroidCamera")});
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==0);
        invoke("WorldEditorCentroidProbe","clearIgnoreList");
        invoke("WorldEditorCentroidProbe","selectObject",{VMValue("WorldCentroidCamera")});
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==1);
        assert(invoke("WorldEditorCentroidProbe","cutSelection").toInt()==0);
        assert(invoke("WorldEditorCentroidProbe","getSelectionSize").toInt()==1);
        invoke("WorldEditorCentroidProbe","clearSelection");
        invoke("WorldEditorCentroidProbe","selectObject",{VMValue("WorldCentroidPlayer")});
        auto* centroidPlayer=EngineObjects::get<ShapeBase>("WorldCentroidPlayer");
        assert(centroidPlayer);
        invoke("WorldEditorCentroidProbe","hideSelection",{VMValue(1)});
        assert(centroidPlayer->hidden);
        invoke("WorldEditorCentroidProbe","hideSelection",{VMValue(0)});
        assert(!centroidPlayer->hidden);
        invoke("WorldEditorCentroidProbe","deleteSelection");
        assert(providerEngine.findObject("WorldCentroidPlayer")==nullptr);
        assert(gui.removeControl("WorldEditorCentroidProbe"));
        assert(providerEngine.deleteScriptObject("WorldCentroidCamera"));
        assert(providerEngine.deleteScriptObject("WorldCentroidNonScene"));
        assert(providerEngine.deleteScriptObject("WorldEditorCentroidProbe"));
        assert(invoke("ListParityProbe","addRow",{VMValue(2),VMValue("beta")}).toInt()==0);
        auto* parityList=gui.findControl("ListParityProbe");
        assert(parityList);
        parityList->fields["rowHeight"]="20";
        assert(invoke("ListParityProbe","addRow",{VMValue(1),VMValue("alpha")}).toInt()==1);
        utilityScript->execute("function ListParityProbe::onSelect(%this, %id, %text) { $listSelect = %id @ \":\" @ %text; }");
        invoke("ListParityProbe","setSelectedById",{VMValue(2)});
        assert(utilityScript->getGlobal("$listSelect").toString()=="2:beta");
        invoke("ListParityProbe","sort",{VMValue(0),VMValue(1)});
        assert(invoke("ListParityProbe","getSelectedId").toInt()==1);
        assert(invoke("ListParityProbe","getRowNumById",{VMValue(2)}).toInt()==1);
        assert(invoke("ListParityProbe","findTextIndex",{VMValue("ALPHA")}).toInt()==0);
        assert(invoke("ListParityProbe","getRowId",{VMValue(9)}).toInt()==-1);
        invoke("ListParityProbe","setRowActive",{VMValue(1),VMValue(0)});
        assert(invoke("ListParityProbe","isRowActive",{VMValue(1)}).toInt()==0);
        assert(invoke("ListParityProbe","getSelectedId").toInt()==-1);
        invoke("ListParityProbe","setRowActive",{VMValue(1),VMValue(1)});
        invoke("ListParityProbe","setSelectedById",{VMValue(2)});
        invoke("ListParityProbe","removeRowById",{VMValue(1)});
        assert(invoke("ListParityProbe","getSelectedId").toInt()==-1);
        assert(parityList->contentH==20.0f);
        invoke("ListParityProbe","removeRowById",{VMValue(2)});
        assert(invoke("ListParityProbe","getSelectedId").toInt()==-1);
        assert(parityList->contentH==0.0f);
        assert(invoke("ListParityProbe","addRow",{VMValue(3),VMValue("gamma")}).toInt()==0);
        assert(invoke("ListParityProbe","setRowById",{VMValue(4),VMValue("delta")}).toInt()==1);
        assert(invoke("ListParityProbe","addRow",{VMValue(5),VMValue("epsilon"),VMValue(0)}).toInt()==2);
        assert(invoke("ListParityProbe","getRowText",{VMValue(0)}).toString()=="epsilon");
        assert(invoke("ListParityProbe","rowCount").toInt()==3);
        assert(parityList->contentH==60.0f);
        assert(parityList->contentW>0.0f);
        utilityScript->execute("new GuiScrollCtrl(ListParityScrollProbe) { extent = \"100 25\"; };");
        auto* listScrollObject=providerEngine.findObject("ListParityScrollProbe");
        auto* listScroll=listScrollObject?gui.soToGui(listScrollObject->name,nullptr):nullptr;
        assert(listScrollObject&&listScroll&&parityList);
        listScroll->extentY=25.0f;
        parityList->fields["rowHeight"]="20";
        listScroll->children.push_back(parityList);
        parityList->parent=listScroll;
        invoke("ListParityProbe","scrollVisible",{VMValue(2)});
        assert(listScroll->scrollY==35.0f);
        invoke("ListParityProbe","scrollVisible",{VMValue(0)});
        assert(listScroll->scrollY==0.0f);
        listScroll->children.clear();
        parityList->parent=nullptr;
        parityList->fields.erase("rowHeight");
        assert(providerEngine.deleteScriptObject(listScrollObject->name));
        invoke("ListParityProbe","clear");
        assert(invoke("ListParityProbe","rowCount").toInt()==0);
        assert(parityList->contentH==0.0f&&parityList->contentW==0.0f);
        assert(invoke("ListParityProbe","addRow",{VMValue(3),VMValue("gamma")}).toInt()==0);
        assert(invoke("ListParityProbe","rowCount").toInt()==1);
        assert(invoke("ListParityProbe","getRowId",{VMValue(0)}).toInt()==3);
        assert(invoke("ListParityProbe","getRowText",{VMValue(0)}).toString()=="gamma");
        assert(invoke("ListParityProbe","getRowTextById",{VMValue(3)}).toString()=="gamma");
        invoke("ListParityProbe","setSelectedRow",{VMValue(0)});
        assert(invoke("ListParityProbe","getSelectedId").toInt()==3);
        assert(utilityScript->getGlobal("$listSelect").toString()=="3:gamma");
        invoke("ListParityProbe","clearSelection");
        assert(invoke("ListParityProbe","getSelectedId").toInt()==-1);
        assert(utilityScript->getGlobal("$listSelect").toString()=="3:gamma");
        invoke("ListParityProbe","removeRow",{VMValue(0)});
        assert(invoke("ListParityProbe","rowCount").toInt()==0);
        assert(parityList->contentH==0.0f);
        invoke("ListParityProbe","clear");
        invoke("ListParityProbe","addRow",{VMValue(11),VMValue("2\tbeta")});
        invoke("ListParityProbe","addRow",{VMValue(12),VMValue("10\talpha")});
        invoke("ListParityProbe","addRow",{VMValue(13),VMValue("2\tAlpha")});
        invoke("ListParityProbe","setSelectedRow",{VMValue(2)});
        invoke("ListParityProbe","sortNumerical",{VMValue(0),VMValue(0)});
        assert(invoke("ListParityProbe","getRowText",{VMValue(0)}).toString()=="10\talpha");
        assert(invoke("ListParityProbe","getRowText",{VMValue(1)}).toString()=="2\tAlpha");
        assert(invoke("ListParityProbe","getRowText",{VMValue(2)}).toString()=="2\tbeta");
        assert(invoke("ListParityProbe","getSelectedId").toInt()==11);
        invoke("PopupParityProbe","add",{VMValue("beta"),VMValue(2)});
        invoke("PopupParityProbe","add",{VMValue("alpha"),VMValue(1)});
        invoke("PopupParityProbe","setSelected",{VMValue(2)});
        invoke("PopupParityProbe","setText",{VMValue("menu title")});
        assert(invoke("PopupParityProbe","getSelected").toInt()==2);
        assert(gui.findControl("PopupParityProbe")->text=="menu title");
        invoke("PopupParityProbe","setText",{VMValue("beta")});
        invoke("PopupParityProbe","sort");
        assert(invoke("PopupParityProbe","getSelected").toInt()==2);
        assert(invoke("PopupParityProbe","getValue").toString()=="beta");
        assert(invoke("PopupParityProbe","getText").toString()=="beta");
        assert(gui.findControl("PopupParityProbe")->menuItems[0].text=="beta");
        assert(gui.findControl("PopupParityProbe")->menuItems[1].text=="alpha");
        invoke("PopupParityProbe","sort",{VMValue(1)});
        assert(gui.findControl("PopupParityProbe")->menuItems[0].text=="alpha");
        assert(gui.findControl("PopupParityProbe")->menuItems[1].text=="beta");
        assert(invoke("PopupParityProbe","getSelected").toInt()==2&&
               invoke("PopupParityProbe","getValue").toString()=="beta");
        assert(invoke("PopupParityProbe","getTextById",{VMValue(1)}).toString()=="alpha");
        assert(invoke("PopupParityProbe","findText",{VMValue("beta")}).toInt()==2);
        assert(invoke("PopupParityProbe","size").toInt()==2);
        invoke("PopupParityProbe","setSelected",{VMValue(999)});
        assert(invoke("PopupParityProbe","getSelected").toInt()==0);
        assert(invoke("PopupParityProbe","getValue").toString().empty());
        invoke("PopupParityProbe","forceOnAction");
        assert(gui.findControl("PopupParityProbe")->menuOpen);
        invoke("PopupParityProbe","clear");
        assert(invoke("PopupParityProbe","getSelected").toInt()==0);
        assert(invoke("PopupParityProbe","getValue").toString().empty());
        assert(!gui.findControl("PopupParityProbe")->menuOpen&&gui.findControl("PopupParityProbe")->hoveredItem==-1);
        invoke("PopupParityProbe","setText",{VMValue("manual text")});
        assert(invoke("PopupParityProbe","getText").toString()=="manual text");
        invoke("PopupParityProbe","setValue",{VMValue("script value")});
        assert(invoke("PopupParityProbe","getValue").toString()=="script value");
        invoke("PopupParityProbe","addScheme",
               {VMValue(4),VMValue("1 2 3"),VMValue("4 5 6"),VMValue("7 8 9")});
        assert(gui.findControl("PopupParityProbe")->fields["schemeColor4"]=="1 2 3");
        invoke("PopupParityProbe","replaceText",{VMValue(0)});
        assert(!gui.findControl("PopupParityProbe")->replaceMenuTextOnSelect);
        invoke("PopupParityProbe","replaceText",{VMValue(1)});
        assert(gui.findControl("PopupParityProbe")->replaceMenuTextOnSelect);
        invoke("PopupParityProbe","replaceText",{VMValue(0)});
        invoke("PopupParityProbe","forceOnAction");
        assert(gui.findControl("PopupParityProbe")->menuOpen);
        invoke("PopupParityProbe","forceClose");
        assert(!gui.findControl("PopupParityProbe")->menuOpen);
        invoke("PopupParityProbe","add",{VMValue("existing"),VMValue(9),VMValue(4)});
        assert(gui.findControl("PopupParityProbe")->menuItems.back().scheme==4);
        invoke("PopupParityProbe","setEnumContent",{VMValue("EnumParityProbe"),VMValue("colors")});
        assert(invoke("PopupParityProbe","size").toInt()==4);
        assert(invoke("PopupParityProbe","getTextById",{VMValue(2)}).toString()=="blue");
        invoke("PopupParityProbe","setEnumContent",{VMValue("EnumParityProbe"),VMValue("numericEnum")});
        assert(invoke("PopupParityProbe","size").toInt()==6);
        assert(invoke("PopupParityProbe","getTextById",{VMValue(22)}).toString()=="twentytwo");
        auto* scrollControl=gui.soToGui("ScrollParityProbe",nullptr);
        assert(scrollControl);
        scrollControl->extentY=100;
        scrollControl->contentH=500;
        scrollControl->scrollY=0;
        invoke("ScrollParityProbe","scrollToTop");
        assert(scrollControl->scrollY==400);
        invoke("ScrollParityProbe","scrollToBottom");
        assert(scrollControl->scrollY==0);
        auto* bitmapControl=gui.soToGui("BitmapParityProbe",nullptr);
        assert(bitmapControl);
        invoke("BitmapParityProbe","setBitmap",{VMValue("gui/testBitmap")});
        invoke("BitmapParityProbe","setValue",{VMValue(11),VMValue(22)});
        assert(bitmapControl->bitmap=="gui/testBitmap");
        assert(bitmapControl->fields["bitmapStartPoint"]=="11 22");
        assert(bitmapControl->text.empty());
        auto* debugFileView=gui.soToGui("DebugFileViewParityProbe",nullptr);
        assert(debugFileView);
        const std::string debugSourcePath="torch_debugfile_open_probe.cs";
        { std::ofstream source(scratch.path / debugSourcePath,std::ios::binary);
          source<<"line one\r\nline two\n"; }
        Engine::instance().fs().addPath(scratchTemplate.c_str());
        assert(invoke("DebugFileViewParityProbe","open",{VMValue(debugSourcePath)}).toInt()==1);
        assert(debugFileView->fields["debugFileName"]==debugSourcePath&&debugFileView->listRows.size()==2&&
               debugFileView->listRowIds==std::vector<int>({1,2})&&debugFileView->listRows[0]=="line one"&&
               debugFileView->listRows[1]=="line two");
        assert(invoke("DebugFileViewParityProbe","open",{VMValue("torch_missing_debugfile_probe.cs")}).toInt()==0);
        assert(debugFileView->listRows.size()==2);
        std::filesystem::remove(scratch.path / debugSourcePath);
        debugFileView->fields["debugFileName"]="manual.cs";
        debugFileView->listRows={"alpha","Beta gamma","needle needle","last"};
        debugFileView->listRowIds={1,2,3,4};
        scrollControl->extentY=28.0f;
        scrollControl->contentH=56.0f;
        scrollControl->scrollY=0.0f;
        scrollControl->children.push_back(debugFileView);
        debugFileView->parent=scrollControl;
        assert(invoke("DebugFileViewParityProbe","getCurrentLine").toString()=="\t-1");
        invoke("DebugFileViewParityProbe","setCurrentLine",{VMValue(2),VMValue(0)});
        assert(invoke("DebugFileViewParityProbe","getCurrentLine").toString()=="\t-1");
        invoke("DebugFileViewParityProbe","setCurrentLine",{VMValue(2),VMValue(1)});
        assert(invoke("DebugFileViewParityProbe","getCurrentLine").toString()=="manual.cs\t2");
        invoke("DebugFileViewParityProbe","setCurrentLine",{VMValue(4),VMValue(0)});
        assert(scrollControl->scrollY==28.0f&&debugFileView->selectedRow==3);
        invoke("DebugFileViewParityProbe","setCurrentLine",{VMValue(1),VMValue(0)});
        assert(scrollControl->scrollY==0.0f&&debugFileView->selectedRow==0);
        scrollControl->children.pop_back();
        debugFileView->parent=nullptr;
        assert(invoke("DebugFileViewParityProbe","findString",{VMValue("NEEDLE")}).toInt()==1);
        const int firstDebugFind=std::atoi(debugFileView->fields["debugCurrentLine"].c_str());
        assert(debugFileView->selectedRow==2);
        assert(invoke("DebugFileViewParityProbe","findString",{VMValue("needle")}).toInt()==1);
        assert(std::atoi(debugFileView->fields["debugCurrentLine"].c_str())==firstDebugFind);
        assert(invoke("DebugFileViewParityProbe","findString",{VMValue("needle")}).toInt()==0);
        assert(debugFileView->selectedRow==-1);
        invoke("DebugFileViewParityProbe","setBreakPosition",{VMValue(1)});
        invoke("DebugFileViewParityProbe","setBreak",{VMValue(1)});
        assert(debugFileView->fields.count("debugBreakPosition:1")&&debugFileView->fields.count("debugBreak:1"));
        invoke("DebugFileViewParityProbe","setBreakPosition",{VMValue(5)});
        invoke("DebugFileViewParityProbe","setBreak",{VMValue(0)});
        assert(!debugFileView->fields.count("debugBreakPosition:5")&&!debugFileView->fields.count("debugBreak:0"));
        invoke("DebugFileViewParityProbe","removeBreak",{VMValue(1)});
        assert(!debugFileView->fields.count("debugBreak:1"));
        invoke("DebugFileViewParityProbe","setBreak",{VMValue(1)});
        invoke("DebugFileViewParityProbe","clearBreakPositions");
        assert(!debugFileView->fields.count("debugBreakPosition:1")&&!debugFileView->fields.count("debugBreak:1"));
        auto* debugView=gui.soToGui("DebugViewParityProbe",nullptr);
        assert(debugView);
        invoke("DebugViewParityProbe","addLine",
               {VMValue("1 2 3"),VMValue("4 5 6"),VMValue("0.1 0.2 0.3")});
        assert(debugView->debugLines.size()==1);
        invoke("DebugViewParityProbe","setText",
               {VMValue(3),VMValue("diagnostic"),VMValue("0.2 0.3 0.4")});
        assert(debugView->debugTextLines[3]=="diagnostic"&&debugView->debugTextColors[3]=="0.2 0.3 0.4");
        invoke("DebugViewParityProbe","clearText",{VMValue(3)});
        assert(debugView->debugTextLines[3].empty());
        invoke("DebugViewParityProbe","setText",{VMValue(4),VMValue("secondary")});
        invoke("DebugViewParityProbe","clearText");
        assert(debugView->debugTextLines[4].empty());
        invoke("DebugViewParityProbe","clearLines");
        assert(debugView->debugLines.empty());
        auto* aviControl=gui.soToGui("AviParityProbe",nullptr);
        assert(aviControl);
        invoke("AviParityProbe","setFilename",{VMValue("missing_test_movie.avi")});
        assert(aviControl->fields["aviFileName"]=="missing_test_movie.avi"&&
               aviControl->fields["done"]=="1");
        invoke("AviParityProbe","play");
        assert(aviControl->fields["done"]=="1");
        invoke("AviParityProbe","stop");
        assert(aviControl->fields["aviPlaying"]=="0"&&aviControl->fields["done"]=="1");
#ifdef TORCH_HAVE_FFMPEG
        const auto aviDirectory=scratch.path / "avi";
        std::filesystem::create_directories(aviDirectory);
        writeTinyAvi(aviDirectory/"tiny.avi");
        FileSystem& aviFiles=Engine::instance().fs();
        const bool originalOnly=aviFiles.isOriginalOnly();
        aviFiles.setOriginalOnly(false);
        aviFiles.addPath(aviDirectory.string().c_str());
        invoke("AviParityProbe","setFilename",{VMValue("tiny.avi")});
        assert(aviControl->fields["done"]=="0");
        invoke("AviParityProbe","play");
        assert(aviControl->fields["aviPlaying"]=="1"&&aviControl->fields["aviFrame"]=="1");
        invoke("AviParityProbe","play");
        assert(aviControl->fields["aviFrame"]=="1"); // playing twice does not restart the stream.
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        GuiShared::updateAvi(*aviControl);
        assert(aviControl->fields["aviFrame"]=="2");
        invoke("AviParityProbe","stop");
        assert(aviControl->fields["done"]=="1"&&aviControl->fields["aviPlaying"]=="0");
        invoke("AviParityProbe","play");
        assert(aviControl->fields["aviPlaying"]=="1"&&aviControl->fields["aviFrame"]=="1");
        for (int frame=0;frame<4&&aviControl->fields["done"]!="1";++frame) {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            GuiShared::updateAvi(*aviControl);
        }
        assert(aviControl->fields["done"]=="1"&&aviControl->fields["aviPlaying"]=="0");
        invoke("AviParityProbe","setFilename",{VMValue("missing_test_movie.avi")});
        assert(aviControl->fields["done"]=="1");
        aviFiles.setOriginalOnly(originalOnly);
        std::filesystem::remove_all(aviDirectory);
#endif
        auto* inventoryControl=gui.soToGui("HudInventoryParityProbe",nullptr);
        assert(inventoryControl);
        invoke("HudInventoryParityProbe","setInventoryBitmap",{VMValue(2),VMValue("gui/inventory")});
        assert(inventoryControl->hudSlots.size()==3);
        assert(inventoryControl->hudSlots[2].bitmap=="gui/inventory"&&!inventoryControl->hudSlots[2].visible);
        invoke("HudInventoryParityProbe","addInventory",{VMValue(2),VMValue(5)});
        assert(inventoryControl->hudSlots[2].amount==5&&inventoryControl->hudSlots[2].visible);
        invoke("HudInventoryParityProbe","setAmount",{VMValue(2),VMValue(9)});
        assert(inventoryControl->hudSlots[2].amount==9);
        invoke("HudInventoryParityProbe","setActiveInventory",{VMValue(2)});
        assert(inventoryControl->activeHudSlot==2&&inventoryControl->hudSlots[2].active);
        invoke("HudInventoryParityProbe","removeInventory",{VMValue(2)});
        assert(!inventoryControl->hudSlots[2].visible&&!inventoryControl->hudSlots[2].active);
        invoke("HudInventoryParityProbe","setBackGroundBitmap",{VMValue("gui/background")});
        invoke("HudInventoryParityProbe","setHighLightBitmap",{VMValue("gui/highlight")});
        invoke("HudInventoryParityProbe","setInfiniteAmountBitmap",{VMValue("gui/infinite")});
        assert(inventoryControl->fields["backgroundBitmap"]=="gui/background");
        assert(inventoryControl->fields["highlightBitmap"]=="gui/highlight");
        assert(inventoryControl->fields["infiniteAmmoBitmap"]=="gui/infinite");
        invoke("HudInventoryParityProbe","clearAll");
        assert(inventoryControl->hudSlots.empty()&&inventoryControl->activeHudSlot==-1);
        auto* weaponsControl=gui.soToGui("HudWeaponsParityProbe",nullptr);
        auto* vehicleWeaponControl=gui.soToGui("HudVehicleWeaponParityProbe",nullptr);
        assert(weaponsControl&&vehicleWeaponControl);
        invoke("HudWeaponsParityProbe","setWeaponBitmap",{VMValue(1),VMValue("gui/weapon")});
        assert(!weaponsControl->hudSlots[1].visible);
        invoke("HudWeaponsParityProbe","addWeapon",{VMValue(1),VMValue(8)});
        invoke("HudWeaponsParityProbe","setAmmo",{VMValue(1),VMValue(4)});
        invoke("HudWeaponsParityProbe","setActiveWeapon",{VMValue(1)});
        invoke("HudWeaponsParityProbe","setBackGroundBitmap",{VMValue("gui/weapons-background")});
        invoke("HudWeaponsParityProbe","setHighLightBitmap",{VMValue("gui/weapons-highlight")});
        invoke("HudWeaponsParityProbe","setInfiniteAmmoBitmap",{VMValue("gui/weapons-infinite")});
        assert(weaponsControl->hudSlots[1].visible&&weaponsControl->hudSlots[1].amount==4&&
               weaponsControl->hudSlots[1].active);
        assert(weaponsControl->fields["backgroundBitmap"]=="gui/weapons-background");
        assert(weaponsControl->fields["highlightBitmap"]=="gui/weapons-highlight");
        assert(weaponsControl->fields["infiniteAmmoBitmap"]=="gui/weapons-infinite");
        invoke("HudWeaponsParityProbe","removeWeapon",{VMValue(1)});
        assert(!weaponsControl->hudSlots[1].visible&&!weaponsControl->hudSlots[1].active);
        invoke("HudWeaponsParityProbe","clearAll");
        assert(weaponsControl->hudSlots.empty()&&weaponsControl->activeHudSlot==-1);
        invoke("HudVehicleWeaponParityProbe","setWeaponBitmap",{VMValue(3),VMValue("gui/vehicle_weapon")});
        invoke("HudVehicleWeaponParityProbe","addWeapon",{VMValue(3),VMValue(6)});
        invoke("HudVehicleWeaponParityProbe","setAmount",{VMValue(3),VMValue(2)});
        invoke("HudVehicleWeaponParityProbe","setActiveWeapon",{VMValue(3)});
        invoke("HudVehicleWeaponParityProbe","setBackGroundBitmap",{VMValue("gui/vehicle-background")});
        invoke("HudVehicleWeaponParityProbe","setHighLightBitmap",{VMValue("gui/vehicle-highlight")});
        invoke("HudVehicleWeaponParityProbe","setInfiniteAmountBitmap",{VMValue("gui/vehicle-infinite")});
        assert(vehicleWeaponControl->hudSlots[3].visible&&vehicleWeaponControl->hudSlots[3].amount==2&&
               vehicleWeaponControl->hudSlots[3].active);
        assert(vehicleWeaponControl->fields["backgroundBitmap"]=="gui/vehicle-background");
        assert(vehicleWeaponControl->fields["highlightBitmap"]=="gui/vehicle-highlight");
        assert(vehicleWeaponControl->fields["infiniteAmountBitmap"]=="gui/vehicle-infinite");
        assert(vehicleWeaponControl->fields["infiniteAmmoBitmap"]=="gui/vehicle-infinite");
        invoke("HudVehicleWeaponParityProbe","removeWeapon",{VMValue(3)});
        invoke("HudVehicleWeaponParityProbe","clearAll");
        assert(vehicleWeaponControl->hudSlots.empty()&&vehicleWeaponControl->activeHudSlot==-1);
        utilityScript->execute("new HudClock(HudClockParityProbe) {};");
        auto* hudClockObject=providerEngine.findObject("HudClockParityProbe");
        assert(hudClockObject&&gui.soToGui(hudClockObject->name,nullptr));
        invoke("HudClockParityProbe","setTime",{VMValue(1.5)});
        const float hudClockMinutes=invoke("HudClockParityProbe","getTime").toFloat();
        assert(hudClockMinutes>1.49f&&hudClockMinutes<=1.5f);
        assert(providerEngine.deleteScriptObject(hudClockObject->name));
        // Exercise the real playback HUD name before a Game exists. Its
        // script clock still uses simulation time, not a demo playhead.
        assert(!Engine::instance().hasGame());
        utilityScript->execute("new HudClock(clockHud) {};");
        auto* stockClock=providerEngine.findObject("clockHud");
        assert(stockClock&&gui.soToGui(stockClock->name,nullptr));
        invoke("clockHud","setTime",{VMValue(-2.0)});
        const float stockClockMinutes=invoke("clockHud","getTime").toFloat();
        assert(stockClockMinutes>=2.0f&&stockClockMinutes<2.01f);
        assert(providerEngine.deleteScriptObject(stockClock->name));
        utilityScript->execute("new ShellTabFrame(ShellTabFrameParityProbe) {};");
        auto* tabFrameObject=providerEngine.findObject("ShellTabFrameParityProbe");
        auto* tabFrameControl=tabFrameObject?gui.soToGui(tabFrameObject->name,nullptr):nullptr;
        assert(tabFrameObject&&tabFrameControl);
        invoke("ShellTabFrameParityProbe","setAltColor",{VMValue(1)});
        assert(tabFrameControl->fields["altColor"]=="1");
        invoke("ShellTabFrameParityProbe","setAltColor",{VMValue(0)});
        assert(tabFrameControl->fields["altColor"]=="0");
        assert(providerEngine.deleteScriptObject(tabFrameObject->name));
        utilityScript->execute("new ShellDlgFrame(ShellDlgFrameParityProbe) {}; new ShellPaneCtrl(ShellPaneCtrlParityProbe) {};");
        for (const char* name : {"ShellDlgFrameParityProbe", "ShellPaneCtrlParityProbe"}) {
            auto* titleObject=providerEngine.findObject(name);
            auto* titleControl=titleObject?gui.soToGui(titleObject->name,nullptr):nullptr;
            assert(titleObject&&titleControl);
            invoke(name,"setTitle",{VMValue("Parity title")});
            assert(titleControl->text=="Parity title");
            assert(providerEngine.deleteScriptObject(titleObject->name));
        }
        utilityScript->execute("new GuiControl(GenericControlValueProbe) {};");
        auto* genericControlObject=providerEngine.findObject("GenericControlValueProbe");
        auto* genericControl=genericControlObject?gui.soToGui(genericControlObject->name,nullptr):nullptr;
        assert(genericControlObject&&genericControl);
        assert(utilityScript->callObjectMethod(genericControlObject->name,"setValue",{VMValue("ignored")}));
        assert(!genericControl->scriptObject()->fields.count("value"));
        VMValue genericValue;
        assert(utilityScript->callObjectMethod(genericControlObject->name,"getValue",{},&genericValue));
        assert(genericValue.toString().empty());
        assert(providerEngine.deleteScriptObject(genericControlObject->name));
        auto* navDisplay=gui.soToGui("HudNavDisplayParityProbe",nullptr);
        assert(navDisplay);
        assert(invoke("HudNavDisplayParityProbe","isMarkerTypeVisible",{VMValue("target")}).toInt()==1);
        invoke("HudNavDisplayParityProbe","setMarkerTypeVisible",{VMValue("Target"),VMValue(0)});
        assert(invoke("HudNavDisplayParityProbe","isMarkerTypeVisible",{VMValue("target")}).toInt()==0);
        invoke("HudNavDisplayParityProbe","setMarkerTypeVisible",{VMValue("Target"),VMValue(1)});
        assert(invoke("HudNavDisplayParityProbe","isMarkerTypeVisible",{VMValue("Target")}).toInt()==1);
        for (const char* marker:{"ClientWaypoint","MissionWaypoint","PotentialTask","AssignedTask"}) {
            invoke("HudNavDisplayParityProbe","setMarkerTypeVisible",{VMValue(marker),VMValue(0)});
            assert(invoke("HudNavDisplayParityProbe","isMarkerTypeVisible",{VMValue(marker)}).toInt()==0);
            invoke("HudNavDisplayParityProbe","setMarkerTypeVisible",{VMValue(marker),VMValue(1)});
            assert(invoke("HudNavDisplayParityProbe","isMarkerTypeVisible",{VMValue(marker)}).toInt()==1);
        }
        assert(invoke("HudNavDisplayParityProbe","isMarkerTypeVisible",{VMValue("unknown")}).toInt()==0);
        invoke("HudNavDisplayParityProbe","keepClientTargetAlive",{VMValue("MissingClientTarget")});
        assert(navDisplay->navKeptTarget.empty());
        utilityScript->execute("new ClientTarget(NavKeepTargetProbe) {};");
        auto* navKeepTarget=providerEngine.findObject("NavKeepTargetProbe");
        assert(navKeepTarget);
        auto* navTargetObject=dynamic_cast<ClientTargetObject*>(navKeepTarget->engine.get());
        assert(navTargetObject);
        navTargetObject->type=ClientTargetObject::PotentialTask;
        invoke("HudNavDisplayParityProbe","keepClientTargetAlive",{VMValue("NavKeepTargetProbe")});
        assert(navDisplay->navKeptTarget==std::to_string(providerEngine.objectId(navKeepTarget)));
        navTargetObject->type=ClientTargetObject::Waypoint;
        invoke("HudNavDisplayParityProbe","keepClientTargetAlive",{VMValue("NavKeepTargetProbe")});
        assert(navDisplay->navKeptTarget.empty());
        assert(providerEngine.deleteScriptObject("NavKeepTargetProbe"));
        invoke("EmailParityProbe","addColumn",
               {VMValue(0),VMValue("From"),VMValue(80),VMValue(40),VMValue(120)});
        invoke("EmailParityProbe","addColumn",
               {VMValue(1),VMValue("Subject"),VMValue(200),VMValue(100),VMValue(300)});
        invoke("EmailParityProbe","addRow",
               {VMValue(1),VMValue("A"),VMValue("Zulu"),VMValue("today"),VMValue(5)});
        auto* emailControl=gui.findControl("EmailParityProbe");
        assert(emailControl);
        emailControl->fields["rowHeight"]="18";
        invoke("EmailParityProbe","addRow",
               {VMValue(2),VMValue("B"),VMValue("Alpha"),VMValue("yesterday"),VMValue(3)});
        invoke("EmailParityProbe","addRow",
               {VMValue(3),VMValue("C"),VMValue("Mike"),VMValue("today"),VMValue(0)});
        assert(emailControl->contentH==54.0f&&emailControl->contentW>0.0f);
        const float emailContentWidth=emailControl->contentW;
        invoke("EmailParityProbe","setRow",
               {VMValue(99),VMValue("Missing"),VMValue("Missing"),VMValue("today"),VMValue(0)});
        assert(emailControl->listRows.size()==3&&emailControl->contentH==54.0f);
        invoke("EmailParityProbe","setRowFlags",{VMValue(1),VMValue(9)});
        invoke("EmailParityProbe","setRowFlags",{VMValue(99),VMValue(7)});
        assert(emailControl->fields["emailFlags0"]=="9");
        invoke("EmailParityProbe","setSortColumn",{VMValue(1)});
        invoke("EmailParityProbe","setSortIncreasing",{VMValue(1)});
        const int emailNoSelection = invoke("EmailParityProbe","getSelectedId").toInt();
        invoke("EmailParityProbe","selectRowById",{VMValue(3)});
        invoke("EmailParityProbe","selectRowById",{VMValue(99)});
        assert(invoke("EmailParityProbe","getSelectedId").toInt()==3);
        invoke("EmailParityProbe","sort");
        assert(emailNoSelection == -1);
        assert(emailControl->fields["sortColumnKey"]=="1"&&emailControl->fields["sortIncreasing"]=="1");
        assert(emailControl->listRowIds==std::vector<int>({2,3,1}));
        assert(invoke("EmailParityProbe","getSelectedId").toInt()==3);
        assert(emailControl->fields["emailFlags0"]=="3"&&
               emailControl->fields["emailFlags1"]=="0"&&
               emailControl->fields["emailFlags2"]=="9");
        invoke("EmailParityProbe","removeRowById",{VMValue(2)});
        assert(emailControl->listRowIds==std::vector<int>({3,1}));
        assert(emailControl->contentH==36.0f);
        assert(emailControl->fields["emailFlags0"]=="0"&&emailControl->fields["emailFlags1"]=="9");
        assert(invoke("EmailParityProbe","findById",{VMValue(1)}).toInt()==1);
        assert(invoke("EmailParityProbe","findById",{VMValue(99)}).toInt()==-1);
        invoke("EmailParityProbe","setRow",{VMValue(3),VMValue("C2"),VMValue("Beta"),VMValue("today"),VMValue(7)});
        assert(emailControl->listRows[0]=="C2\tBeta\ttoday"&&emailControl->fields["emailFlags0"]=="7");
        invoke("EmailParityProbe","selectRowById",{VMValue(3)});
        invoke("EmailParityProbe","removeRowByIndex",{VMValue(0)});
        assert(emailControl->listRowIds==std::vector<int>({1}));
        assert(emailControl->contentH==18.0f);
        invoke("EmailParityProbe","clear");
        assert(emailControl->listRows.empty()&&emailControl->listRowIds.empty()&&
               emailControl->selectedRow==-1&&emailControl->contentH==0.0f);
        assert(emailControl->contentW==emailContentWidth);
        assert(!emailControl->fields.count("emailFlags0")&&!emailControl->fields.count("emailFlags1"));
        assert(emailControl->contentH==0.0f);
        auto* messageVectorControl=gui.soToGui("MessageVectorControlProbe",nullptr);
        assert(messageVectorControl);
        assert(invoke("MessageVectorControlProbe","attach",{VMValue("MissingMessageVector")}).toInt()==0);
        assert(invoke("MessageVectorControlProbe","attach",{VMValue("MessageVectorNativeParity")}).toInt()==1);
        assert(messageVectorControl->fields["messageVector"]=="MessageVectorNativeParity");
        assert(messageVectorControl->text=="message line");
        utilityScript->getNatives().at("messagevector::pushbackline")(
            {VMValue("MessageVectorNativeParity"),VMValue("second line"),VMValue(38)});
        assert(messageVectorControl->text=="message line\nsecond line");
        std::string dumpLine="quoted \" and slash \\\n\t";
        dumpLine.push_back('\x01');
        utilityScript->getNatives().at("messagevector::pushbackline")(
            {VMValue("MessageVectorNativeParity"),VMValue(dumpLine),VMValue(42)});
        const std::string messageVectorDump="torch_message_vector_dump.txt";
        utilityScript->getNatives().at("messagevector::dump")(
            {VMValue("MessageVectorNativeParity"),VMValue(messageVectorDump),VMValue("Message header")});
        std::ifstream messageVectorDumpFile(messageVectorDump,std::ios::binary);
        const std::string messageVectorDumpText((std::istreambuf_iterator<char>(messageVectorDumpFile)),{});
        assert(messageVectorDumpText=="Message header\n3\n37 message line\n38 second line\n"
               "42 quoted \\\" and slash \\\\"
               "\\n\\t\\x01\n");
        messageVectorDumpFile.close();
        std::remove(messageVectorDump.c_str());
        assert(messageVectorControl->text=="message line\nsecond line\n"+dumpLine);
        assert(utilityScript->getNatives().at("messagevector::popbackline")(
            {VMValue("MessageVectorNativeParity")}).toInt()==1);
        assert(messageVectorControl->text=="message line\nsecond line");
        assert(utilityScript->getNatives().at("messagevector::insertline")(
            {VMValue("MessageVectorNativeParity"),VMValue(1),VMValue("inserted line"),VMValue(39)}).toInt()==1);
        assert(messageVectorControl->text=="message line\ninserted line\nsecond line");
        utilityScript->getNatives().at("messagevector::pushfrontline")(
            {VMValue("MessageVectorNativeParity"),VMValue("first line"),VMValue(37)});
        assert(messageVectorControl->text=="first line\nmessage line\ninserted line\nsecond line");
        assert(utilityScript->getNatives().at("messagevector::deleteline")(
            {VMValue("MessageVectorNativeParity"),VMValue(2)}).toInt()==1);
        assert(messageVectorControl->text=="first line\nmessage line\nsecond line");
        assert(utilityScript->getNatives().at("messagevector::popbackline")(
            {VMValue("MessageVectorNativeParity")}).toInt()==1);
        assert(messageVectorControl->text=="first line\nmessage line");
        assert(utilityScript->getNatives().at("messagevector::popfrontline")(
            {VMValue("MessageVectorNativeParity")}).toInt()==1);
        assert(messageVectorControl->text=="message line");
        utilityScript->getNatives().at("messagevector::deleteline")(
            {VMValue("MessageVectorNativeParity"),VMValue(0)});
        assert(messageVectorControl->text.empty());
        utilityScript->getNatives().at("messagevector::clear")({VMValue("MessageVectorNativeParity")});
        assert(messageVectorControl->text.empty());
        assert(invoke("MessageVectorControlProbe","attach",{VMValue("MissingMessageVector")}).toInt()==0);
        assert(messageVectorControl->fields["messageVector"]=="MessageVectorNativeParity");
        invoke("MessageVectorControlProbe","detach");
        assert(!messageVectorControl->fields.count("messageVector"));
        utilityScript->getNatives().at("messagevector::pushbackline")(
            {VMValue("MessageVectorNativeParity"),VMValue("detached line"),VMValue(40)});
        assert(messageVectorControl->text.empty());
        utilityScript->execute("new MessageVector(HudMessageVector) {}; new GuiControl(HudChatParityProbe) {}; new ScriptObject(HudChatLineTag) {};");
        const bool madePageDown=providerEngine.findObject("chatPageDown")==nullptr;
        if (madePageDown) utilityScript->execute("new GuiControl(chatPageDown) {};");
        auto* hudChat=gui.soToGui("HudChatParityProbe",nullptr);
        auto* pageDown=gui.soToGui("chatPageDown",nullptr);
        auto* hudChatScript=providerEngine.findObject("HudChatParityProbe");
        assert(hudChat&&pageDown&&hudChatScript);
        hudChatScript->className="HudChat";
        hudChat->className="HudChat";
        pageDown->visible=false;
        const int chatTagId=providerEngine.objectId(providerEngine.findObject("HudChatLineTag"));
        utilityScript->setGlobal("$LastHudTarget",VMValue(chatTagId));
        utilityScript->setGlobal("$pref::HudMessageLogSize",VMValue(2));
        invoke("HudChatParityProbe","addLine",{VMValue("one")});
        invoke("HudChatParityProbe","addLine",{VMValue("two")});
        invoke("HudChatParityProbe","addLine",{VMValue("three")});
        auto* hudMessageVector=providerEngine.findObject("HudMessageVector");
        assert(hudMessageVector&&hudMessageVector->internals["__lineCount"].toInt()==2&&
               hudMessageVector->internals["__line0"].toString()=="two"&&
               hudMessageVector->internals["__line1"].toString()=="three"&&
               hudMessageVector->internals["__lineTag1"].toInt()==0&&
               !providerEngine.findObject("HudChatLineTag")&&
               utilityScript->getGlobal("$LastHudTarget").toInt()==0);
        assert(hudChat->hudLines==std::vector<std::string>({"two","three"}));
        pageDown->visible=true;
        invoke("HudChatParityProbe","addLine",{VMValue("four")});
        assert(pageDown->visible&&hudMessageVector->internals["__lineCount"].toInt()==3&&
               hudChat->hudLines==std::vector<std::string>({"two","three","four"}));
        utilityScript->getNatives().at("messagevector::clear")({VMValue("HudMessageVector")});
        assert(gui.removeControl("HudChatParityProbe"));
        assert(providerEngine.deleteScriptObject("HudChatParityProbe"));
        if (madePageDown) {
            assert(gui.removeControl("chatPageDown"));
            assert(providerEngine.deleteScriptObject("chatPageDown"));
        }
        assert(providerEngine.deleteScriptObject("HudMessageVector"));
        utilityScript->setGlobal("$pref::HudMessageLogSize",VMValue(40));
        utilityScript->execute("new GuiControl(HudCommandMsgParityProbe) {};");
        auto* commandHud=gui.soToGui("HudCommandMsgParityProbe",nullptr);
        auto* commandHudScript=providerEngine.findObject("HudCommandMsgParityProbe");
        assert(commandHud&&commandHudScript);
        commandHud->className="HudCommandMsg";
        commandHudScript->className="HudCommandMsg";
        for (int line=0;line<31;++line)
            invoke("HudCommandMsgParityProbe","addLine",{VMValue("command "+std::to_string(line))});
        assert(commandHud->hudLines.size()==30&&commandHud->hudLines.front()=="command 1"&&
               commandHud->hudLines.back()=="command 30");
        assert(gui.removeControl("HudCommandMsgParityProbe"));
        assert(providerEngine.deleteScriptObject("HudCommandMsgParityProbe"));
        const auto sequenceCount=invoke("DTSViewParityProbe","getSeqCount").toInt();
        const std::string sequences=invoke("DTSViewParityProbe","getAnimationSequences").toString();
        assert(sequenceCount>0&&!sequences.empty());
        assert((int)std::count(sequences.begin(),sequences.end(),'\t')+1==sequenceCount);
        const auto nodePoseBytes=Engine::instance().fs().read("shapes/turret_base_large.dts");
        assert(!nodePoseBytes.empty());
        const DTSLoadResult nodePoseShape=loadDTS(nodePoseBytes.data(),nodePoseBytes.size(),"turret_base_large.dts");
        {
            DTSLoadResult scalePoseShape;
            scalePoseShape.nodes.push_back({"ScaledThreadNode",-1});
            scalePoseShape.defaultLocalTransforms.emplace_back();
            scalePoseShape.defaultTransforms.emplace_back();
            DTSShape::Animation sequence;
            sequence.duration=1.0f;
            DTSShape::Keyframe first{};
            first.time=0.0f; first.nodeIndex=0;
            first.hasRotation=false; first.hasTranslation=false; first.hasScale=true;
            first.scale={1,1,1};
            DTSShape::Keyframe last=first;
            last.time=1.0f; last.scale={3,2,1};
            sequence.keyframes={first,last};
            scalePoseShape.animations.push_back(sequence);
            const auto pose=dtsThreadsPose(scalePoseShape,{{0,0.5f}});
            assert(pose.size()==1);
            assert(std::fabs(pose[0].m[0][0]-2.0f)<1e-4f&&
                   std::fabs(pose[0].m[1][1]-1.5f)<1e-4f&&
                   std::fabs(pose[0].m[2][2]-1.0f)<1e-4f);
            DTSShape::Animation base;
            base.duration=1.0f;
            DTSShape::Keyframe baseKey{};
            baseKey.nodeIndex=0; baseKey.hasRotation=false; baseKey.hasScale=false;
            baseKey.hasTranslation=true; baseKey.translation={10,0,0};
            base.keyframes={baseKey};
            DTSShape::Animation overlay;
            overlay.duration=1.0f; overlay.blend=true;
            DTSShape::Keyframe overlayKey{};
            overlayKey.nodeIndex=0; overlayKey.hasRotation=false; overlayKey.hasScale=false;
            overlayKey.hasTranslation=true; overlayKey.translation={0,2,0};
            overlay.keyframes={overlayKey};
            scalePoseShape.animations={base,overlay};
            const auto blendedPose=dtsThreadsPose(scalePoseShape,{{0,0.5f},{1,0.5f}});
            assert(std::fabs(blendedPose[0].m[0][3]-10.0f)<1e-4f&&
                   std::fabs(blendedPose[0].m[1][3]-2.0f)<1e-4f);
        }
        int animatedSequence=-1,animatedNode=-1;
        MatrixF expectedNodePose;
        for (size_t sequence=0;sequence<nodePoseShape.animations.size()&&animatedSequence<0;++sequence) {
            const auto pose=dtsThreadsPose(nodePoseShape,{{(int)sequence,0.5f}});
            for (size_t node=0;node<pose.size();++node) {
                bool changed=false;
                for (int r=0;r<4&&!changed;++r) for (int c=0;c<4;++c)
                    if (std::fabs(pose[node].m[r][c]-nodePoseShape.defaultTransforms[node].m[r][c])>1e-4f) {
                        changed=true;
                        break;
                    }
                if (changed) {
                    animatedSequence=(int)sequence;
                    animatedNode=(int)node;
                    expectedNodePose=pose[node];
                    break;
                }
            }
        }
        assert(animatedSequence>=0&&animatedNode>=0);
        utilityScript->execute("datablock StaticShapeData(NodePoseTargetData) { shapeFile = \"turret_base_large.dts\"; };"
                               "new StaticShape(NodePoseTarget) { dataBlock = NodePoseTargetData; };");
        auto* nodePoseTarget=EngineObjects::get<ShapeBase>("NodePoseTarget");
        assert(nodePoseTarget);
        nodePoseTarget->threads[0].sequence=animatedSequence;
        nodePoseTarget->threads[0].pos=0.5f;
        MatrixF actualNodePose;
        assert(shapeCollisionNodePose(*nodePoseTarget,animatedNode,actualNodePose));
        for (int r=0;r<4;++r) for (int c=0;c<4;++c)
            assert(std::fabs(actualNodePose.m[r][c]-expectedNodePose.m[r][c])<1e-4f);
        nodePoseTarget->threads[0].pos=0.75f;
        const MatrixF advancedExpected=dtsThreadsPose(nodePoseShape,{{animatedSequence,0.75f}})[animatedNode];
        assert(shapeCollisionNodePose(*nodePoseTarget,animatedNode,actualNodePose));
        for (int r=0;r<4;++r) for (int c=0;c<4;++c)
            assert(std::fabs(actualNodePose.m[r][c]-advancedExpected.m[r][c])<1e-4f);
        int mountZeroNode=-1;
        for (size_t i=0;i<nodePoseShape.nodes.size();++i)
            if (strcasecmp(nodePoseShape.nodes[i].name.c_str(),"mount0")==0) {
                mountZeroNode=(int)i;
                break;
            }
        bool checkedAnimatedMount=false;
        if (mountZeroNode>=0) {
            for (size_t sequence=0;sequence<nodePoseShape.animations.size()&&!checkedAnimatedMount;++sequence) {
                const auto mountPose=dtsThreadsPose(nodePoseShape,{{(int)sequence,0.5f}});
                bool changed=false;
                for (int r=0;r<4&&!changed;++r) for (int c=0;c<4;++c)
                    if (std::fabs(mountPose[mountZeroNode].m[r][c]-
                                  nodePoseShape.defaultTransforms[mountZeroNode].m[r][c])>1e-4f) {
                        changed=true;
                        break;
                    }
                if (!changed) continue;
                nodePoseTarget->threads[1].sequence=(int)sequence;
                nodePoseTarget->threads[1].state=ShapeBase::ScriptThread::Pause;
                nodePoseTarget->threads[1].pos=0.5f;
                const auto expectedMount=ShapeNodeTransform::toTorque(mountPose[mountZeroNode]);
                const auto actualMount=nodePoseTarget->getMountTransform(0);
                for (size_t i=0;i<actualMount.size();++i)
                    assert(std::fabs(actualMount[i]-expectedMount[i])<1e-4f);
                nodePoseTarget->threads[1].state=ShapeBase::ScriptThread::Stop;
                const auto stoppedMount=nodePoseTarget->getMountTransform(0);
                const auto bindMount=ShapeNodeTransform::toTorque(
                    nodePoseShape.defaultTransforms[mountZeroNode]);
                for (size_t i=0;i<stoppedMount.size();++i)
                    assert(std::fabs(stoppedMount[i]-bindMount[i])<1e-4f);
                checkedAnimatedMount=true;
            }
        }
        assert(checkedAnimatedMount);
        ScriptEngine::instance().deleteScriptObject("NodePoseTarget");
        ScriptEngine::instance().deleteScriptObject("NodePoseTargetData");
        VMValue filterValue;
        assert(utilityScript->callObjectMethod("FilterParityProbe","identity",{}));
        assert(utilityScript->callObjectMethod("FilterParityProbe","getValue",{},&filterValue));
        assert(filterValue.toString()=="0.00000 0.25000 0.50000 0.75000 1.00000 ");
        assert(utilityScript->callObjectMethod("FilterParityProbe","setValue",{VMValue(0.125f)}));
        assert(utilityScript->callObjectMethod("FilterParityProbe","setValue",{}));
        assert(utilityScript->callObjectMethod("FilterParityProbe","getValue",{},&filterValue));
        assert(filterValue.toString()=="0.12500 ");
        assert(utilityScript->callObjectMethod("FilterParityProbe","setValue",
                                               {VMValue("0.125 0.5 0.875")}));
        assert(utilityScript->callObjectMethod("FilterParityProbe","getValue",{},&filterValue));
        assert(filterValue.toString()=="0.12500 0.50000 0.87500 ");
        assert(utilityScript->callObjectMethod("FilterParityProbe","setValue",
                                               {VMValue(0.25f),VMValue(0.75f)}));
        assert(utilityScript->callObjectMethod("FilterParityProbe","getValue",{},&filterValue));
        assert(filterValue.toString()=="0.25000 0.75000 ");
        assert(utilityScript->callObjectMethod("FilterDefaultProbe","identity",{}));
        assert(utilityScript->callObjectMethod("FilterDefaultProbe","getValue",{},&filterValue));
        assert(filterValue.toString()=="0.00000 0.16667 0.33333 0.50000 0.66667 0.83333 1.00000 ");
        assert(utilityScript->callObjectMethod("MLTextParityProbe","setText",{VMValue("abc")}));
        auto* mlTextControl=gui.findControl("MLTextParityProbe");
        assert(mlTextControl&&mlTextControl->cursorPos==0);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","setCursorPosition",{VMValue(1)},&filterValue));
        assert(filterValue.toInt()==0&&mlTextControl->cursorPos==1);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","setCursorPosition",{VMValue(2)},&filterValue));
        assert(filterValue.toInt()==1&&mlTextControl->cursorPos==3);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","addText",{VMValue("d"),VMValue(0)}));
        assert(mlTextControl->text=="abcd"&&mlTextControl->cursorPos==3);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","addText",{VMValue("!"),VMValue(1)}));
        assert(mlTextControl->text=="abcd!"&&mlTextControl->cursorPos==0);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","setCursorPosition",{VMValue(50)},&filterValue));
        assert(filterValue.toInt()==1&&mlTextControl->cursorPos==5);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","getText",{},&filterValue));
        assert(filterValue.toString()=="abcd!");
        utilityScript->execute("new GuiScrollCtrl(MLTextScrollProbe) { extent = \"100 50\"; };");
        auto* mlScrollObject=providerEngine.findObject("MLTextScrollProbe");
        auto* mlScroll=mlScrollObject?gui.soToGui(mlScrollObject->name,nullptr):nullptr;
        assert(mlScrollObject&&mlScroll);
        mlScroll->contentH=200.0f;
        mlScroll->extentY=50.0f;
        mlScroll->children.push_back(mlTextControl);
        mlTextControl->parent=mlScroll;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","scrollToTop",{}));
        assert(mlScroll->scrollY==150.0f);
        mlScroll->scrollY=0.0f;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","addText",
                                                {VMValue(" tail"),VMValue(1)}));
        assert(mlTextControl->cursorPos==0&&mlScroll->scrollY==150.0f);
        mlTextControl->text="a\na\na\na\na\na\na\na\n<tag:0041>target";
        mlScroll->scrollY=0.0f;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","scrollToTag",{VMValue(41)}));
        assert(mlScroll->scrollY==47.0f);
        const float previousMLWidth=mlTextControl->extentX;
        mlTextControl->extentX=40.0f;
        mlTextControl->text=std::string(40,'x')+"<tag:43>target";
        mlTextControl->mlTagPositions.clear();
        mlScroll->contentH=200.0f;
        mlScroll->scrollY=0.0f;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","scrollToTag",{VMValue(43)}));
        assert(mlScroll->scrollY>0.0f);
        mlTextControl->text="<lmargin:20>"+std::string(20,'x')+"<tag:44>target";
        mlTextControl->mlTagPositions.clear();
        mlScroll->scrollY=0.0f;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","scrollToTag",{VMValue(44)}));
        assert(mlScroll->scrollY>0.0f);
        mlTextControl->extentX=previousMLWidth;
        mlScroll->scrollY=3.0f;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","scrollToTag",{VMValue(42)}));
        assert(mlScroll->scrollY==3.0f);
        mlScroll->scrollY=0.0f;
        mlTextControl->mlTagPositions[42]=96.0f;
        assert(utilityScript->callObjectMethod("MLTextParityProbe","setText",{VMValue("reset") }));
        assert(mlTextControl->cursorPos==0&&mlScroll->scrollY==150.0f&&mlTextControl->mlTagPositions.empty());
        mlScroll->children.clear();
        mlTextControl->parent=nullptr;
        assert(providerEngine.deleteScriptObject(mlScrollObject->name));
        const std::string mlSource="<color:255 0 0>marked</color>";
        assert(utilityScript->callObjectMethod("MLTextParityProbe","setText",{VMValue(mlSource)}));
        assert(mlTextControl->cursorPos==0);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","getText",{},&filterValue));
        assert(filterValue.toString()==mlSource);
        assert(utilityScript->callObjectMethod("MLTextParityProbe","addText",{VMValue("+tail"),VMValue(0)}));
        assert(utilityScript->callObjectMethod("MLTextParityProbe","getText",{},&filterValue));
        assert(filterValue.toString()==mlSource+"+tail");
        VMValue voteValue;
        assert(utilityScript->callObjectMethod("VoteParityProbe","setQuorumValue",{VMValue(1.5f)}));
        assert(utilityScript->callObjectMethod("VoteParityProbe","getQuorumValue",{},&voteValue));
        assert(voteValue.toFloat()==1.0f);
        assert(utilityScript->callObjectMethod("VoteParityProbe","setPassValue",{VMValue(-1.0f)}));
        assert(utilityScript->callObjectMethod("VoteParityProbe","getPassValue",{},&voteValue));
        assert(voteValue.toFloat()==0.0f);
        assert(invoke("VoteParityProbe","getQuorumValue").toString()=="1.000000");
        assert(invoke("VoteParityProbe","getPassValue").toString()=="0.000000");
        invoke("VoteParityProbe","setYesValue",{VMValue(0.375f)});
        assert(invoke("VoteParityProbe","getYesValue").toString()=="0.375000");
        invoke("VoteParityProbe","setNoValue",{VMValue(1.25f)});
        assert(invoke("VoteParityProbe","getNoValue").toString()=="1.000000");
        VMValue chunkedBitmapSetResult;
        assert(utilityScript->callObjectMethod("ChunkedBitmapParityProbe","setBitmap",
                                               {VMValue("gui/testChunked") },&chunkedBitmapSetResult));
        assert(chunkedBitmapSetResult.toString().empty());
        auto* chunkedBitmap=gui.findControl("ChunkedBitmapParityProbe");
        auto* chunkedBitmapScript=chunkedBitmap?chunkedBitmap->scriptObject():nullptr;
        assert(chunkedBitmap&&chunkedBitmapScript&&chunkedBitmap->bitmap=="gui/testChunked"&&
               chunkedBitmapScript->fields["bitmap"].toString()=="gui/testChunked");
        invoke("ShellArrayParityProbe","addColumn",
               {VMValue(4),VMValue("Name"),VMValue(120),VMValue(60),VMValue(240),VMValue("left")});
        auto* shellArray=gui.findControl("ShellArrayParityProbe");
        assert(shellArray&&invoke("ShellArrayParityProbe","getNumColumns").toInt()==1);
        assert(invoke("ShellArrayParityProbe","getColumnKey",{VMValue(0)}).toInt()==4);
        assert(invoke("ShellArrayParityProbe","getColumnKey",{VMValue(-1)}).toInt()==-1);
        assert(invoke("ShellArrayParityProbe","getColumnKey",{VMValue(1)}).toInt()==-1);
        assert(invoke("ShellArrayParityProbe","getColumnWidth",{VMValue(0)}).toInt()==120);
        invoke("ShellArrayParityProbe","addColumn",
               {VMValue(5),VMValue("Clamped"),VMValue(300),VMValue(60),VMValue(250),VMValue("numeric")});
        assert(invoke("ShellArrayParityProbe","getNumColumns").toInt()==2);
        assert(invoke("ShellArrayParityProbe","getColumnWidth",{VMValue(1)}).toInt()==250);
        invoke("ShellArrayParityProbe","addColumn",
               {VMValue(6),VMValue("Minimum"),VMValue(0),VMValue(1),VMValue(50),VMValue("center")});
        assert(invoke("ShellArrayParityProbe","getColumnWidth",{VMValue(2)}).toInt()==2);
        invoke("ShellArrayParityProbe","addRow");
        assert(invoke("ShellArrayParityProbe","rowCount").toInt()==1&&shellArray->listRows[0].empty());
        // Retail ShellFancyArray::addRow takes no arguments (argc 2..2): a call
        // with any is rejected and adds nothing.
        invoke("ShellArrayParityProbe","addRow",
               {VMValue(99),VMValue("named row")});
        assert(invoke("ShellArrayParityProbe","rowCount").toInt()==1);
        invoke("ShellArrayParityProbe","setNumRows",{VMValue(3)});
        assert(invoke("ShellArrayParityProbe","rowCount").toInt()==3);
        invoke("ShellArrayParityProbe","setSortColumn",{VMValue(4)});
        assert(invoke("ShellArrayParityProbe","getSortColumnKey").toInt()==4);
        assert(invoke("ShellArrayParityProbe","getSortIncreasing").toInt()==1);
        invoke("ShellArrayParityProbe","setSortColumn",{VMValue(4)});
        assert(invoke("ShellArrayParityProbe","getSortIncreasing").toInt()==0);
        invoke("ShellArrayParityProbe","setSortColumn",{VMValue(5)});
        assert(invoke("ShellArrayParityProbe","getSortColumnKey").toInt()==5);
        invoke("ShellArrayParityProbe","setSortIncreasing",{VMValue(1)});
        assert(invoke("ShellArrayParityProbe","getSortIncreasing").toInt()==1);
        invoke("ShellArrayParityProbe","setSecondarySortColumn",{VMValue(5)});
        assert(invoke("ShellArrayParityProbe","getSecondarySortColumnKey").toInt()==-1);
        invoke("ShellArrayParityProbe","setSecondarySortColumn",{VMValue(6)});
        assert(invoke("ShellArrayParityProbe","getSecondarySortColumnKey").toInt()==6);
        assert(invoke("ShellArrayParityProbe","getSecondarySortIncreasing").toInt()==1);
        invoke("ShellArrayParityProbe","setSecondarySortColumn",{VMValue(6)});
        assert(invoke("ShellArrayParityProbe","getSecondarySortIncreasing").toInt()==0);
        invoke("ShellArrayParityProbe","setSecondarySortIncreasing",{VMValue(1)});
        assert(invoke("ShellArrayParityProbe","getSecondarySortIncreasing").toInt()==1);
        invoke("ShellArrayParityProbe","setSelectedRow",{VMValue(1)});
        assert(invoke("ShellArrayParityProbe","getSelectedRow").toInt()==1);
        invoke("ShellArrayParityProbe","setNumRows",{VMValue(1)});
        assert(invoke("ShellArrayParityProbe","getSelectedRow").toInt()==-1);
        assert(shellArray->contentH==14.0f);
        invoke("ShellArrayParityProbe","setNumRows",{VMValue(3)});
        assert(shellArray->contentH==42.0f);
        utilityScript->execute("new GuiScrollCtrl(ShellArrayScrollProbe) { extent = \"100 28\"; };");
        auto* shellScrollObject=providerEngine.findObject("ShellArrayScrollProbe");
        auto* shellScroll=shellScrollObject?gui.soToGui(shellScrollObject->name,nullptr):nullptr;
        assert(shellScrollObject&&shellScroll);
        shellScroll->extentY=28.0f;
        shellArray->fields["rowHeight"]="14";
        shellScroll->children.push_back(shellArray);
        shellArray->parent=shellScroll;
        invoke("ShellArrayParityProbe","scrollVisible",{VMValue(2)});
        assert(shellScroll->scrollY==14.0f);
        invoke("ShellArrayParityProbe","scrollVisible",{VMValue(0)});
        assert(shellScroll->scrollY==0.0f);
        shellScroll->children.clear();
        shellArray->parent=nullptr;
        shellArray->fields.erase("rowHeight");
        assert(providerEngine.deleteScriptObject(shellScrollObject->name));
        shellArray->fields["rowColor0"]="1 0 0";
        shellArray->fields["rowStyle1"]="bold";
        shellArray->fields["rowActive2"]="0";
        invoke("ShellArrayParityProbe","clearColumns");
        assert(shellArray->listColumns.empty()&&shellArray->sbColumns.empty());
        assert(invoke("ShellArrayParityProbe","getNumColumns").toInt()==0);
        assert(invoke("ShellArrayParityProbe","getColumnWidth",{VMValue(0)}).toInt()==0);
        invoke("ShellArrayParityProbe","clearList");
        assert(invoke("ShellArrayParityProbe","rowCount").toInt()==0);
        assert(!shellArray->fields.count("rowColor0")&&!shellArray->fields.count("rowStyle1")&&
               !shellArray->fields.count("rowActive2"));
        invoke("FancyTextParityProbe","addRow",{VMValue(83),VMValue("Fancy row")});
        assert(invoke("FancyTextParityProbe","rowCount").toInt()==1);
        assert(invoke("FancyTextParityProbe","getRowText",{VMValue(0)}).toString()=="Fancy row");
        assert(invoke("FancyTextParityProbe","getRowText",{VMValue(1)}).toString().empty());
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        invoke("FancyTextParityProbe","addRow",{VMValue(84),VMValue("Second row")});
        invoke("FancyTextParityProbe","setSelectedRow",{VMValue(0)});
        invoke("FancyTextParityProbe","removeRow",{VMValue(1)});
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        assert(invoke("FancyTextParityProbe","findTextIndex",{VMValue("Fancy row")}).toInt()==0);
        assert(invoke("FancyTextParityProbe","findTextIndex",{VMValue("fancy row")}).toInt()==-1);
        assert(invoke("FancyTextParityProbe","findTextIndex",{VMValue("missing")}).toInt()==-1);
        assert(invoke("FancyTextParityProbe","getRowId",{VMValue(0)}).toInt()==83);
        assert(invoke("FancyTextParityProbe","getRowId",{VMValue(-1)}).toInt()==-1);
        assert(invoke("FancyTextParityProbe","getRowId",{VMValue(1)}).toInt()==-1);
        assert(invoke("FancyTextParityProbe","getRowTextById",{VMValue(83)}).toString()=="Fancy row");
        assert(invoke("FancyTextParityProbe","getRowTextById",{VMValue(999)}).toString().empty());
        assert(invoke("FancyTextParityProbe","getRowNumById",{VMValue(83)}).toInt()==0);
        assert(invoke("FancyTextParityProbe","getRowNumById",{VMValue(999)}).toInt()==-1);
        invoke("FancyTextParityProbe","setRowStyle",{VMValue(0),VMValue(7)});
        invoke("FancyTextParityProbe","setRowStyle",{VMValue(0),VMValue(7)});
        invoke("FancyTextParityProbe","setRowStyle",{VMValue(9),VMValue(12)});
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(0)}).toInt()==7);
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(1)}).toInt()==0);
        assert(!gui.findControl("FancyTextParityProbe")->fields.count("rowStyle9"));
        assert(invoke("FancyTextParityProbe","getRowStyleById",{VMValue(83)}).toInt()==7);
        assert(invoke("FancyTextParityProbe","getRowStyleById",{VMValue(999)}).toInt()==0);
        utilityScript->execute("function FancyTextParityProbe::onSelect(%this, %id, %text) { $fancySelect = %id @ \":\" @ %text; }");
        assert(invoke("FancyTextParityProbe","setSelectedById",{VMValue(83)}).toInt()==1);
        assert(utilityScript->getGlobal("$fancySelect").toString()=="83:Fancy row");
        assert(invoke("FancyTextParityProbe","setSelectedById",{VMValue(999)}).toInt()==0);
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        invoke("FancyTextParityProbe","setRowById",{VMValue(84),VMValue("Second row")});
        assert(invoke("FancyTextParityProbe","rowCount").toInt()==2);
        assert(invoke("FancyTextParityProbe","getRowTextById",{VMValue(84)}).toString()=="Second row");
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(1)}).toInt()==0);
        assert(invoke("FancyTextParityProbe","isRowActive",{VMValue(84)}).toInt()==1);
        invoke("FancyTextParityProbe","setRowById",{VMValue(83),VMValue("Updated row")});
        assert(invoke("FancyTextParityProbe","getRowTextById",{VMValue(83)}).toString()=="Updated row");
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(0)}).toInt()==7);
        invoke("FancyTextParityProbe","setSelectedRow",{VMValue(0)});
        invoke("FancyTextParityProbe","removeRowById",{VMValue(84)});
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        const std::vector<VMValue> fancyStyle{VMValue(3),VMValue("Arial"),VMValue(12),
                                               VMValue("255 0 0"),VMValue("0 255 0"),VMValue("0 0 255")};
        auto zeroStyle=fancyStyle;
        zeroStyle[0]=VMValue(0);
        assert(invoke("FancyTextParityProbe","addStyle",zeroStyle).toInt()==0);
        assert(invoke("FancyTextParityProbe","addStyle",fancyStyle).toInt()==1);
        assert(invoke("FancyTextParityProbe","addStyle",fancyStyle).toInt()==0);
        assert(gui.findControl("FancyTextParityProbe")->fields["styleSet3.fontType"]=="Arial");
        assert(gui.findControl("FancyTextParityProbe")->fields["styleSet3.fontColor"]=="255 0 0");
        assert(invoke("FancyTextParityProbe","setRowStyleById",{VMValue(83),VMValue(3)}).toInt()==1);
        assert(invoke("FancyTextParityProbe","setRowStyleById",{VMValue(999),VMValue(3)}).toInt()==0);
        assert(invoke("FancyTextParityProbe","getRowStyleById",{VMValue(83)}).toInt()==3);
        invoke("FancyTextParityProbe","setRowStyle",{VMValue(9),VMValue(5)});
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(9)}).toInt()==0);
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(0)}).toInt()==3);
        invoke("FancyTextParityProbe","addRow",{VMValue(84),VMValue("Second row")});
        invoke("FancyTextParityProbe","setSelectedById",{VMValue(83)});
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==83);
        invoke("FancyTextParityProbe","removeRow",{VMValue(1)});
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        invoke("FancyTextParityProbe","setSelectedById",{VMValue(83)});
        invoke("FancyTextParityProbe","addRow",{VMValue(82),VMValue("Inserted row"),VMValue(0)});
        assert(invoke("FancyTextParityProbe","getRowId",{VMValue(0)}).toInt()==82);
        assert(invoke("FancyTextParityProbe","getRowId",{VMValue(1)}).toInt()==83);
        assert(invoke("FancyTextParityProbe","getRowStyle",{VMValue(1)}).toInt()==3);
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==83);
        assert(invoke("FancyTextParityProbe","getSelectedRow").toInt()==1);
        const std::string lastFancySelection=utilityScript->getGlobal("$fancySelect").toString();
        invoke("FancyTextParityProbe","clearSelection");
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        assert(utilityScript->getGlobal("$fancySelect").toString()==lastFancySelection);
        auto* fancyTextControl=gui.findControl("FancyTextParityProbe");
        assert(fancyTextControl);
        fancyTextControl->listColumns.clear();
        invoke("FancyTextParityProbe","addColumn",
               {VMValue(10),VMValue("Name"),VMValue(120),VMValue(40),VMValue(160),VMValue("left")});
        invoke("FancyTextParityProbe","addColumn",
               {VMValue(20),VMValue("Count"),VMValue(80),VMValue(40),VMValue(100),VMValue("numeric")});
        fancyTextControl->listRows={"same\t10","same\t2","same\t1"};
        fancyTextControl->listRowIds={83,84,85};
        fancyTextControl->selectedRow=1;
        invoke("FancyTextParityProbe","setSortColumn",{VMValue(20)});
        invoke("FancyTextParityProbe","sort");
        assert((fancyTextControl->listRowIds==std::vector<int>{85,84,83}));
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==84);
        invoke("FancyTextParityProbe","setSortIncreasing",{VMValue(0)});
        invoke("FancyTextParityProbe","sort");
        assert((fancyTextControl->listRowIds==std::vector<int>{83,84,85}));
        invoke("FancyTextParityProbe","setRowColor",{VMValue(0),VMValue("1 0 0")});
        invoke("FancyTextParityProbe","setRowActive",{VMValue(82),VMValue(0)});
        invoke("FancyTextParityProbe","clear");
        assert(invoke("FancyTextParityProbe","rowCount").toInt()==0);
        assert(invoke("FancyTextParityProbe","getSelectedId").toInt()==-1);
        assert(fancyTextControl&&!fancyTextControl->fields.count("rowColor0")&&
               !fancyTextControl->fields.count("rowStyle1")&&!fancyTextControl->fields.count("rowActive0"));
        invoke("EditPrimitiveParityProbe","renderLine",
               {VMValue("0 0 0"),VMValue("1 2 3"),VMValue(3)});
        invoke("EditPrimitiveParityProbe","renderSphere",
               {VMValue("4 5 6"),VMValue(2),VMValue(1)});
        invoke("EditPrimitiveParityProbe","renderCircle",
               {VMValue("7 8 9"),VMValue("0 0 1"),VMValue(3),VMValue(8)});
        invoke("EditPrimitiveParityProbe","renderTriangle",
               {VMValue("0 0 0"),VMValue("1 0 0"),VMValue("0 1 0")});
        auto* editControl=gui.findControl("EditPrimitiveParityProbe");
        assert(editControl&&editControl->editPrimitives.size()==4);
        assert(editControl->editPrimitives[0].type==GuiControl::EditPrimitive::Line);
        assert(editControl->editPrimitives[0].width==3.0f);
        assert(editControl->editPrimitives[0].color.r==1.0f&&editControl->editPrimitives[0].color.g==0.0f);
        assert(editControl->editPrimitives[1].type==GuiControl::EditPrimitive::Sphere&&
               editControl->editPrimitives[1].segments==16);
        assert(editControl->editPrimitives[2].type==GuiControl::EditPrimitive::Circle&&
               editControl->editPrimitives[2].segments==8);
        assert(editControl->editPrimitives[3].type==GuiControl::EditPrimitive::Triangle);
        auto* editorControl=gui.soToGui("EditorControlParityProbe",nullptr);
        auto* editParent=gui.soToGui("EditorControlParentProbe",nullptr);
        assert(editorControl&&editParent);
        editParent->extentX=100; editParent->extentY=80;
        invoke("EditorControlParityProbe","toggle");
        assert(editorControl->fields["editMode"]=="0"&&!editorControl->active);
        invoke("EditorControlParityProbe","toggle");
        assert(editorControl->fields["editMode"]=="1"&&editorControl->active);
        invoke("EditorControlParityProbe","setRoot",{VMValue("EditorControlParentProbe")});
        invoke("EditorControlParityProbe","setCurrentAddSet",{VMValue("EditorControlParentProbe")});
        invoke("EditorControlParityProbe","addNewCtrl",{VMValue("EditorControlFirstProbe")});
        invoke("EditorControlParityProbe","addNewCtrl",{VMValue("EditorControlSecondProbe")});
        auto* editorFirst=gui.findControl("EditorControlFirstProbe");
        auto* editorSecond=gui.findControl("EditorControlSecondProbe");
        assert(editorFirst&&editorSecond&&!editorFirst->selected&&editorSecond->selected);
        assert(editParent->children==std::vector<GuiControl*>({editorFirst,editorSecond}));
        invoke("EditorControlParityProbe","pushToBack");
        assert(editParent->children==std::vector<GuiControl*>({editorSecond,editorFirst}));
        invoke("EditorControlParityProbe","bringToFront");
        assert(editParent->children==std::vector<GuiControl*>({editorFirst,editorSecond}));
        invoke("EditorControlParityProbe","select",{VMValue("EditorControlFirstProbe")});
        assert(editorFirst->selected&&!editorSecond->selected);
        editorFirst->extentX=10; editorFirst->extentY=20;
        editorFirst->posX=3; editorFirst->posY=4;
        invoke("EditorControlParityProbe","toggle");
        assert(!editorControl->active&&!editorFirst->selected&&
               !editorControl->fields.count("editSelectedControl"));
        invoke("EditorControlParityProbe","justify",{VMValue("centerBoth")});
        assert(editorFirst->posX==3&&editorFirst->posY==4);
        invoke("EditorControlParityProbe","toggle");
        assert(editorControl->active&&!editorFirst->selected&&!editorControl->fields.count("editAddSet"));
        invoke("EditorControlParityProbe","select",{VMValue("EditorControlFirstProbe")});
        invoke("EditorControlParityProbe","justify",{VMValue("centerBoth")});
        assert(editorFirst->posX==45&&editorFirst->posY==30);
        invoke("EditorControlParityProbe","select",{VMValue("EditorControlParityProbe")});
        assert(!editorFirst->selected&&!editorSecond->selected&&editorControl->selected&&
               editorControl->fields["editSelectedControl"]=="EditorControlParityProbe");
        invoke("EditorControlParityProbe","setRoot",{VMValue("EditorControlSecondProbe")});
        assert(!editorFirst->selected&&!editorControl->fields.count("editSelectedControl")&&
               editorControl->fields["editRoot"]=="EditorControlSecondProbe");
        invoke("EditorControlParityProbe","setRoot",{VMValue("EditorControlParentProbe")});
        GuiControl frameSet, frameCell0, frameCell1, frameCell2, frameCell3;
        frameSet.className="GuiFrameSetCtrl";
        frameSet.extentX=100; frameSet.extentY=50;
        frameSet.fields["columns"]="0 60"; frameSet.fields["rows"]="0 30";
        frameSet.fields["borderWidth"]="4";
        frameSet.children={&frameCell0,&frameCell1,&frameCell2,&frameCell3};
        for (auto* child:frameSet.children) child->parent=&frameSet;
        GuiRenderer::layoutFrameSet(&frameSet);
        assert(frameCell0.posX==0&&frameCell0.posY==0);
        assert(frameCell0.extentX==56&&frameCell0.extentY==26);
        assert(frameCell1.posX==60&&frameCell1.extentX==40);
        assert(frameCell2.posY==30&&frameCell2.extentY==20);
        assert(frameCell3.posX==60&&frameCell3.posY==30);
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","frameMinExtent",
                                               {VMValue(0),VMValue(50),VMValue(10)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","frameMinExtent",
                                               {VMValue(1),VMValue(30),VMValue(10)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","frameMinExtent",
                                               {VMValue(2),VMValue(50),VMValue(10)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","frameMinExtent",
                                               {VMValue(3),VMValue(30),VMValue(10)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","setColumnOffset",
                                               {VMValue(1),VMValue(40)}));
        VMValue frameOffset;
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","getColumnOffset",
                                               {VMValue(1)},&frameOffset));
        assert(frameOffset.toInt()==60);
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","setColumnOffset",
                                               {VMValue(1),VMValue(55)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","getColumnOffset",
                                               {VMValue(1)},&frameOffset));
        assert(frameOffset.toInt()==55);
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","setColumnOffset",
                                                {VMValue(1),VMValue(95)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","getColumnOffset",
                                                {VMValue(1)},&frameOffset));
        assert(frameOffset.toInt()==55);
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","setRowOffset",
                                                {VMValue(1),VMValue(35)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","getRowOffset",
                                                {VMValue(1)},&frameOffset));
        assert(frameOffset.toInt()==35);
        assert(invoke("FrameSetConstraintProbe","getColumnOffset",{VMValue(-1)}).toInt()==0);
        assert(invoke("FrameSetConstraintProbe","getColumnOffset",{VMValue(2)}).toInt()==0);
        assert(invoke("FrameSetConstraintProbe","getRowOffset",{VMValue(-1)}).toInt()==0);
        assert(invoke("FrameSetConstraintProbe","getRowOffset",{VMValue(2)}).toInt()==0);
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","setRowOffset",
                                                {VMValue(1),VMValue(45)}));
        assert(utilityScript->callObjectMethod("FrameSetConstraintProbe","getRowOffset",
                                                {VMValue(1)},&frameOffset));
        assert(frameOffset.toInt()==35);
        invoke("FrameSetConstraintProbe","frameBorder",{VMValue(1),VMValue("alwaysOff")});
        invoke("FrameSetConstraintProbe","frameMovable",{VMValue(1),VMValue("alwaysOn")});
        assert(invoke("FrameSetConstraintProbe","getColumnCount").toInt()==2);
        assert(invoke("FrameSetConstraintProbe","getRowCount").toInt()==2);
        auto* constraintSet=gui.findControl("FrameSetConstraintProbe");
        assert(constraintSet);
        GuiRenderer::layoutFrameSet(constraintSet);
        assert(constraintSet->children[0]->extentX==51&&constraintSet->children[1]->posX==55);
        assert(constraintSet->children[2]->extentX==51&&constraintSet->children[3]->posX==55);
        assert(invoke("FrameSetConstraintProbe","getColumnCount").toInt()==2);
        assert(invoke("FrameSetConstraintProbe","getRowCount").toInt()==2);
        invoke("FrameSetConstraintProbe","addColumn");
        assert(invoke("FrameSetConstraintProbe","getColumnCount").toInt()==3);
        assert(invoke("FrameSetConstraintProbe","getColumnOffset",{VMValue(1)}).toInt()==34);
        invoke("FrameSetConstraintProbe","removeColumn");
        assert(invoke("FrameSetConstraintProbe","getColumnCount").toInt()==2);
        assert(invoke("FrameSetConstraintProbe","getColumnOffset",{VMValue(1)}).toInt()==62);
        invoke("FrameSetConstraintProbe","addRow");
        assert(invoke("FrameSetConstraintProbe","getRowCount").toInt()==3);
        assert(invoke("FrameSetConstraintProbe","getRowOffset",{VMValue(1)}).toInt()==22);
        invoke("FrameSetConstraintProbe","removeRow");
        assert(invoke("FrameSetConstraintProbe","getRowCount").toInt()==2);
        assert(invoke("FrameSetConstraintProbe","getRowOffset",{VMValue(1)}).toInt()==27);
        utilityScript->execute("new GuiFrameSetCtrl(FrameSetMinBalanceProbe) { extent = \"200 100\";"
                               "columns = \"0 100\"; rows = \"0 50\"; borderWidth = \"4\";"
                               "frameMinExtent0 = \"50 10\"; frameMinExtent1 = \"30 10\";"
                               "frameMinExtent2 = \"50 10\"; frameMinExtent3 = \"30 10\"; };");
        invoke("FrameSetMinBalanceProbe","addColumn");
        assert(invoke("FrameSetMinBalanceProbe","getColumnOffset",{VMValue(1)}).toInt()==75);
        assert(invoke("FrameSetMinBalanceProbe","getColumnOffset",{VMValue(2)}).toInt()==130);
        invoke("FrameSetMinBalanceProbe","addRow");
        assert(invoke("FrameSetMinBalanceProbe","getRowOffset",{VMValue(1)}).toInt()==38);
        assert(invoke("FrameSetMinBalanceProbe","getRowOffset",{VMValue(2)}).toInt()==76);
        while (invoke("FrameSetMinBalanceProbe","getColumnCount").toInt()>0)
            invoke("FrameSetMinBalanceProbe","removeColumn");
        invoke("FrameSetMinBalanceProbe","removeColumn");
        assert(invoke("FrameSetMinBalanceProbe","getColumnCount").toInt()==0);
        while (invoke("FrameSetMinBalanceProbe","getRowCount").toInt()>0)
            invoke("FrameSetMinBalanceProbe","removeRow");
        invoke("FrameSetMinBalanceProbe","removeRow");
        assert(invoke("FrameSetMinBalanceProbe","getRowCount").toInt()==0);
        assert(providerEngine.deleteScriptObject("FrameSetMinBalanceProbe"));
        utilityScript->execute("new GuiCanvas(FrameSetCanvasProbe) {};");
        auto* frameCanvas=providerEngine.findObject("FrameSetCanvasProbe");
        assert(frameCanvas&&gui.soToGui(frameCanvas->name,nullptr)==gui.getCanvas());
        gui.dialogStackForDebug().push_back(constraintSet);
        assert(!gui.handleInput(62,10,true));
        assert(constraintSet->frameDragAxis==0);
        gui.handleDragRelease();
        invoke("FrameSetConstraintProbe","frameBorder",{VMValue(1),VMValue("dynamic")});
        invoke("FrameSetConstraintProbe","frameMovable",{VMValue(1),VMValue("alwaysOff")});
        assert(!gui.handleInput(62,10,true));
        assert(constraintSet->frameDragAxis==0);
        gui.handleDragRelease();
        invoke("FrameSetConstraintProbe","frameMovable",{VMValue(1),VMValue("alwaysOn")});
        assert(gui.handleInput(62,10,true));
        assert(constraintSet->frameDragAxis==1&&constraintSet->frameDragIndex==1);
        assert(gui.handleDrag(68,10));
        GuiRenderer::layoutFrameSet(constraintSet);
        assert(constraintSet->children[0]->extentX==64&&constraintSet->children[1]->posX==68);
        gui.handleDragRelease();
        assert(constraintSet->frameDragAxis==0&&constraintSet->frameDragIndex==-1);
        assert(gui.handleInput(20,30,true));
        assert(constraintSet->frameDragAxis==2&&constraintSet->frameDragIndex==1);
        assert(gui.handleDrag(20,35));
        assert(constraintSet->fields["rows"]=="0 35");
        GuiRenderer::layoutFrameSet(constraintSet);
        assert(constraintSet->children[0]->extentY==31&&constraintSet->children[2]->posY==35);
        gui.handleDragRelease();
        gui.dialogStackForDebug().clear();
        assert(providerEngine.deleteScriptObject(frameCanvas->name));
        invoke("TabParityProbe","addTab",{VMValue(42),VMValue("FortyTwo"),VMValue(0)});
        invoke("TabParityProbe","addTab",{VMValue(7),VMValue("Seven"),VMValue(1),VMValue(0)});
        invoke("TabParityProbe","addTab",{VMValue(15),VMValue("Fifteen"),VMValue(2)});
        invoke("TabParityProbe","addSet",{VMValue(3),VMValue("gui/alternateTabs"),VMValue("5 5 5"),
                                          VMValue("50 50 0"),VMValue("5 5 5")});
        auto* tabControl=gui.findControl("TabParityProbe");
        assert(tabControl&&tabControl->tabSets[3]=="gui/alternateTabs");
        invoke("TabParityProbe","clearTabSets");
        assert(tabControl->tabSets.empty());
        invoke("TabParityProbe","addSet",{VMValue(3),VMValue("gui/alternateTabs"),VMValue("5 5 5"),
                                          VMValue("50 50 0"),VMValue("5 5 5")});
        assert(invoke("TabParityProbe","tabCount").toInt()==3);
        assert(invoke("TabParityProbe","getTabId",{VMValue(0)}).toInt()==7);
        assert(invoke("TabParityProbe","getTabIndex",{VMValue(42)}).toInt()==1);
        assert(invoke("TabParityProbe","getTabSet",{VMValue(7)}).toInt()==1);
        assert(invoke("TabParityProbe","getTabSetByIndex",{VMValue(2)}).toInt()==2);
        assert(invoke("TabParityProbe","getTabText",{VMValue(42)}).toString()=="FortyTwo");
        assert(invoke("TabParityProbe","getTabText",{VMValue(999)}).toString().empty());
        invoke("TabParityProbe","addTab",{VMValue(31),VMValue("Inserted"),VMValue(0),VMValue(1)});
        assert(invoke("TabParityProbe","getTabId",{VMValue(1)}).toInt()==31);
        assert(invoke("TabParityProbe","getTabIndex",{VMValue(42)}).toInt()==2);
        assert(tabControl->scriptObject()->fields["gui[1]"].toString()=="Inserted");
        invoke("TabParityProbe","removeTab",{VMValue(31)});
        assert(invoke("TabParityProbe","getTabIndex",{VMValue(42)}).toInt()==1);
        invoke("TabParityProbe","setTabText",{VMValue(42),VMValue("FortyTwoRenamed")});
        assert(invoke("TabParityProbe","getTabText",{VMValue(42)}).toString()=="FortyTwoRenamed");
        invoke("TabParityProbe","setTabActive",{VMValue(42),VMValue(0)});
        assert(invoke("TabParityProbe","isTabActive",{VMValue(1)}).toInt()==0);
        utilityScript->execute("function TabParityProbe::onSelect(%this, %id, %text) { $tabSelect = %id @ \":\" @ %text; }");
        invoke("TabParityProbe","setSelected",{VMValue(42)});
        assert(invoke("TabParityProbe","getSelectedTab").toInt()==1);
        assert(invoke("TabParityProbe","getSelectedId").toInt()==42);
        assert(invoke("TabParityProbe","getSelectedText").toString()=="FortyTwoRenamed");
        assert(utilityScript->getGlobal("$tabSelect").toString()=="42:FortyTwoRenamed");
        invoke("TabParityProbe","setSelectedByIndex",{VMValue(0)});
        assert(invoke("TabParityProbe","getSelectedId").toInt()==7);
        assert(utilityScript->getGlobal("$tabSelect").toString()=="7:Seven");
        invoke("TabParityProbe","sort");
        assert(invoke("TabParityProbe","getTabId",{VMValue(0)}).toInt()==7);
        assert(invoke("TabParityProbe","getTabId",{VMValue(1)}).toInt()==15);
        assert(invoke("TabParityProbe","getTabId",{VMValue(2)}).toInt()==42);
        assert(invoke("TabParityProbe","getSelectedId").toInt()==7);
        invoke("TabParityProbe","removeSet",{VMValue(2)});
        assert(invoke("TabParityProbe","tabCount").toInt()==2);
        assert(invoke("TabParityProbe","getSelectedId").toInt()==7);
        invoke("TabParityProbe","removeTabByIndex",{VMValue(1)});
        assert(invoke("TabParityProbe","tabCount").toInt()==1);
        assert(invoke("TabParityProbe","getSelectedId").toInt()==7);
        assert(utilityScript->getGlobal("$tabSelect").toString()=="7:Seven");
        invoke("TabParityProbe","removeTab",{VMValue(7)});
        assert(invoke("TabParityProbe","tabCount").toInt()==0);
        invoke("TabParityProbe","addTab",{VMValue(100),VMValue("Temporary")});
        invoke("TabParityProbe","setSelected",{VMValue(100)});
        invoke("TabParityProbe","clear");
        assert(invoke("TabParityProbe","tabCount").toInt()==0);
        assert(tabControl->tabSets.count(3)==1);
        assert(invoke("TabParityProbe","getSelectedTab").toInt()==-1);
        assert(invoke("TabParityProbe","getSelectedId").toInt()==-1);
        assert(invoke("TabParityProbe","getSelectedText").toString().empty());
        assert(invoke("TabParityProbe","getTabId",{VMValue(-1)}).toInt()==-1);
        assert(invoke("TabParityProbe","getTabId",{VMValue(0)}).toInt()==-1);
        assert(invoke("TabParityProbe","getTabIndex",{VMValue(42)}).toInt()==-1);
        assert(invoke("TabParityProbe","getTabSet",{VMValue(42)}).toInt()==0);
        assert(invoke("TabParityProbe","getTabSetByIndex",{VMValue(-1)}).toInt()==-1);
        assert(invoke("TabParityProbe","getTabText",{VMValue(42)}).toString().empty());
        assert(invoke("TabParityProbe","isTabActive",{VMValue(0)}).toInt()==1);
        assert(invoke("CreatorTreeParityProbe","getSelected").toInt()==-1);
        const int creatorGroup=invoke("CreatorTreeParityProbe","addGroup",
                                      {VMValue(0),VMValue("Shapes")}).toInt();
        assert(creatorGroup>0);
        assert(invoke("CreatorTreeParityProbe","addGroup",
                       {VMValue(0),VMValue("shapes")}).toInt()==creatorGroup);
        assert(invoke("CreatorTreeParityProbe","getParent",{VMValue(creatorGroup)}).toInt()==0);
        assert(invoke("CreatorTreeParityProbe","getParent",{VMValue(999)}).toInt()==-1);
        assert(invoke("CreatorTreeParityProbe","addGroup",{VMValue(999),VMValue("Invalid")}).toInt()==-1);
        assert(invoke("CreatorTreeParityProbe","addItem",
                      {VMValue(999),VMValue("Invalid"),VMValue("")}).toInt()==-1);
        const int creatorItem=invoke("CreatorTreeParityProbe","addItem",
                                      {VMValue(creatorGroup),VMValue("tree.dts"),VMValue("createTree();")}).toInt();
        assert(creatorItem>creatorGroup);
        auto* creatorControl=gui.findControl("CreatorTreeParityProbe");
        assert(creatorControl&&creatorControl->treeItems.size()==2&&creatorControl->treeItems[0].expanded);
        assert(creatorControl->treeItems[1].text=="tree.dts"&&
               creatorControl->treeItems[1].data=="createTree();");
        assert(invoke("CreatorTreeParityProbe","isGroup",{VMValue(creatorGroup)}).toInt()==1);
        assert(invoke("CreatorTreeParityProbe","isGroup",{VMValue(creatorItem)}).toInt()==0);
        assert(invoke("CreatorTreeParityProbe","getParent",{VMValue(creatorItem)}).toInt()==creatorGroup);
        assert(invoke("CreatorTreeParityProbe","getValue",{VMValue(creatorItem)}).toString()=="createTree();");
        assert(invoke("CreatorTreeParityProbe","selectItem",{VMValue(creatorItem)}).toInt()==1);
        assert(invoke("CreatorTreeParityProbe","getSelected").toInt()==creatorItem);
        assert(invoke("CreatorTreeParityProbe","fileNameMatch",
                      {VMValue("W"),VMValue("HEAVY"),VMValue("wHeavy_armor.dts")}).toInt()==1);
        assert(invoke("CreatorTreeParityProbe","fileNameMatch",
                      {VMValue("W"),VMValue("HEAVY"),VMValue("iHeavy_armor.dts")}).toInt()==0);
        invoke("CreatorTreeParityProbe","clear");
        assert(invoke("CreatorTreeParityProbe","getSelected").toInt()==-1);
        assert(creatorControl->treeItems.empty()&&creatorControl->nextTreeItemId==1);
        assert(invoke("CreatorTreeParityProbe","addGroup",{VMValue(0),VMValue("Restarted")}).toInt()==1);
        invoke("CreatorTreeParityProbe","clear");
        assert(gui.removeControl("ListParityProbe"));
        assert(gui.removeControl("PopupParityProbe"));
        assert(gui.removeControl("EmailParityProbe"));
        assert(gui.removeControl("DTSViewParityProbe"));
        assert(gui.removeControl("EditPrimitiveParityProbe"));
        assert(gui.removeControl("FilterParityProbe"));
        assert(gui.removeControl("VoteParityProbe"));
        assert(gui.removeControl("ChunkedBitmapParityProbe"));
        assert(gui.removeControl("ShellArrayParityProbe"));
        assert(gui.removeControl("FancyTextParityProbe"));
        assert(gui.removeControl("EditorControlParityProbe"));
        assert(gui.removeControl("EditorControlFirstProbe"));
        assert(gui.removeControl("EditorControlSecondProbe"));
        assert(gui.removeControl("FrameSetConstraintProbe"));
        assert(gui.removeControl("EditorControlParentProbe"));
        Engine::instance().gui=previousGui;
        assert(gui.removeControl("TabParityProbe"));
        assert(gui.removeControl("CreatorTreeParityProbe"));
        for (const char* name:{"ListParityProbe","PopupParityProbe","EmailParityProbe","DTSViewParityProbe","EditPrimitiveParityProbe","FilterParityProbe","FilterDefaultProbe","MLTextParityProbe","DebugFileViewParityProbe","DebugViewParityProbe","AviParityProbe","ScrollParityProbe","BitmapParityProbe","HudInventoryParityProbe","HudWeaponsParityProbe","HudVehicleWeaponParityProbe","HudNavDisplayParityProbe","VoteParityProbe","ChunkedBitmapParityProbe","ShellArrayParityProbe","FancyTextParityProbe","EditorControlParityProbe","EditorControlParentProbe","EditorControlFirstProbe","EditorControlSecondProbe","FrameSetConstraintProbe","FrameConstraintCell0","FrameConstraintCell1","FrameConstraintCell2","FrameConstraintCell3","TabParityProbe","CreatorTreeParityProbe","MessageVectorControlProbe","EnumParityProbe"})
            if (providerEngine.findObject(name)) assert(providerEngine.deleteScriptObject(name));
    }
    {
        auto* area = new ScriptObject;
        area->name = "MissionArea";
        area->className = "MissionArea";
        area->fields["area"] = VMValue("1 2 3 4");
        providerEngine.addObject(area);
        const auto& natives = utilityScript->getNatives();
        auto get = natives.find("missionareaeditor::getarea");
        auto set = natives.find("missionareaeditor::setarea");
        assert(get != natives.end() && set != natives.end());
        assert(get->second({VMValue("MissionAreaEditor")}).toString() == "1 2 3 4");
        set->second({VMValue("MissionAreaEditor"), VMValue(10), VMValue(20), VMValue(30), VMValue(40)});
        assert(area->fields["area"].toString() == "10 20 30 40");
        if (Engine::instance().hasGame()) {
            const auto& missionArea=Engine::instance().game().world().missionArea;
            assert(missionArea.valid&&missionArea.x==10&&missionArea.z==-20&&
                   missionArea.width==30&&missionArea.height==40);
        }
        set->second({VMValue("MissionAreaEditor"),VMValue("20 30 40 50")});
        assert(area->fields["area"].toString()=="20 30 40 50");
        const auto update=natives.find("missionareaeditor::updateterrain");
        assert(update!=natives.end());
        if (Engine::instance().hasGame()) {
            area->fields["area"]="30 40 50 60";
            update->second({VMValue("MissionAreaEditor")});
            const auto& missionArea=Engine::instance().game().world().missionArea;
            assert(missionArea.valid&&missionArea.x==30&&missionArea.z==-40&&
                   missionArea.width==50&&missionArea.height==60);
            const auto center=natives.find("missionareaeditor::centerworld");
            assert(center!=natives.end());
            center->second({VMValue("MissionAreaEditor")});
            const auto& game=Engine::instance().game();
            assert(game.isFreeCamActive());
            const Point3F target=game.getFreeCamTarget();
            assert(std::fabs(target.x-55.0f)<1e-4f&&std::fabs(target.z+70.0f)<1e-4f);
        }
    }
    {
        auto* area = new ScriptObject;
        area->name = "MissionArea";
        area->className = "MissionArea";
        area->fields["area"] = VMValue("1 2 3 4");
        providerEngine.addObject(area);
        const auto& natives = utilityScript->getNatives();
        auto get = natives.find("missionareaeditor::getarea");
        auto set = natives.find("missionareaeditor::setarea");
        assert(get != natives.end() && set != natives.end());
        assert(get->second({VMValue("MissionAreaEditor")}).toString() == "1 2 3 4");
        set->second({VMValue("MissionAreaEditor"), VMValue(10), VMValue(20), VMValue(30), VMValue(40)});
        assert(area->fields["area"].toString() == "10 20 30 40");
    }
    {
        GuiRenderer commanderGui;
        GuiRenderer* previousGui=Engine::instance().gui;
        Engine::instance().gui=&commanderGui;
        utilityScript->execute("new GuiCommanderMap(CommanderMapModeProbe) {};");
        auto* mapObject=providerEngine.findObject("CommanderMapModeProbe");
        assert(mapObject);
        auto* mapControl=commanderGui.soToGui("CommanderMapModeProbe",nullptr);
        assert(mapControl&&mapControl->className=="GuiCommanderMap");
        auto setMode=[&](const std::string& mode) {
            assert(utilityScript->callObjectMethod(mapObject->name,"setMouseMode",{VMValue(mode)}));
        };
        auto getMode=[&]() {
            VMValue result;
            assert(utilityScript->callObjectMethod(mapObject->name,"getMouseMode",{},&result));
            return result.toString();
        };
        setMode("select");
        assert(getMode()=="select");
        setMode("MOVE");
        assert(getMode()=="move");
        setMode("zoom");
        assert(getMode()=="zoom");
        setMode("select");
        assert(getMode()=="select");
        setMode("invalid");
        assert(getMode()=="select");
        auto* commanderMap=dynamic_cast<CommanderMap*>(mapControl->behavior.get());
        assert(commanderMap);
        assert(utilityScript->callObjectMethod(mapObject->name,"resetCamera",{}));
        assert(commanderMap->followTargetId()==-1);
        const Point3F resetMapCamera=commanderMap->cameraPosition();
        assert(resetMapCamera.x==0&&resetMapCamera.y==0&&resetMapCamera.z==0);
        VMValue controlSelectionResult;
        assert(utilityScript->callObjectMethod(mapObject->name,"selectControlObject",{},&controlSelectionResult));
        assert(controlSelectionResult.toInt()==0);
        assert(utilityScript->callObjectMethod(mapObject->name,"cameraMove",{VMValue("LEFT"),VMValue(1)}));
        assert(commanderMap->cameraMoveBits()==1);
        assert(utilityScript->callObjectMethod(mapObject->name,"cameraMove",{VMValue("right"),VMValue(1)}));
        assert(commanderMap->cameraMoveBits()==3);
        assert(utilityScript->callObjectMethod(mapObject->name,"cameraMove",{VMValue("left"),VMValue(0)}));
        assert(commanderMap->cameraMoveBits()==2);
        assert(utilityScript->callObjectMethod(mapObject->name,"cameraMove",{VMValue("unknown"),VMValue(1)}));
        assert(commanderMap->cameraMoveBits()==2);
        assert(utilityScript->callObjectMethod(mapObject->name,"setTargetTypeVisible",
                                                {VMValue(42),VMValue(1)}));
        assert(commanderMap->isTypeVisible(42));
        assert(utilityScript->callObjectMethod(mapObject->name,"setTargetTypeVisible",
                                                {VMValue(42),VMValue(0)}));
        assert(!commanderMap->isTypeVisible(42));
        const uint32_t hudCountBefore=HUDTargetList::count();
        const float waypointPosition[3]={2.0f,3.0f,4.0f};
        ClientTargetObject* waypoint=ClientTargets::create(-1,waypointPosition);
        assert(waypoint);
        waypoint->type=ClientTargetObject::Waypoint;
        assert(HUDTargetList::addTarget(waypoint,false,0));
        const HUDTargetList::Entry* hudEntry=HUDTargetList::entry(hudCountBefore);
        assert(hudEntry&&hudEntry->target==waypoint);
        VMValue selectionResult;
        assert(utilityScript->callObjectMethod(mapObject->name,"selectClientTarget",
            {VMValue(std::to_string(providerEngine.objectId(waypoint->script))),VMValue(1)},&selectionResult));
        assert(selectionResult.toInt()==1);
        auto* waypointMapEntry=commanderMap->findEntry(hudEntry->handle+CommanderMap::HudBase);
        assert(waypointMapEntry&&(waypointMapEntry->flags&CommanderMap::SelectedFlag));
        assert(providerEngine.deleteScriptObject(std::to_string(providerEngine.objectId(waypoint->script))));
        const uint32_t potentialIndex=HUDTargetList::count();
        ClientTargetObject* potential=ClientTargets::create(-1,waypointPosition);
        assert(potential);
        potential->type=ClientTargetObject::PotentialTask;
        assert(HUDTargetList::addTarget(potential,true,1000));
        const HUDTargetList::Entry* potentialHud=HUDTargetList::entry(potentialIndex);
        assert(potentialHud&&potentialHud->target==potential);
        assert(utilityScript->callObjectMethod(mapObject->name,"selectClientTarget",
            {VMValue(std::to_string(providerEngine.objectId(potential->script))),VMValue(1)},&selectionResult));
        assert(selectionResult.toInt()==1);
        auto* potentialMapEntry=commanderMap->findEntry(potentialHud->handle+CommanderMap::HudBase);
        assert(potentialMapEntry&&(potentialMapEntry->flags&CommanderMap::SelectedFlag)&&
               (potentialMapEntry->flags&CommanderMap::PotentialTaskFlag));
        assert(utilityScript->callObjectMethod(mapObject->name,"followLastSelected",{}));
        assert(commanderMap->followTargetId()==potentialHud->handle+CommanderMap::HudBase);
        assert(utilityScript->callObjectMethod(mapObject->name,"resetCamera",{}));
        assert(commanderMap->followTargetId()==-1);
        assert(providerEngine.deleteScriptObject(std::to_string(providerEngine.objectId(potential->script))));
        assert(providerEngine.deleteScriptObject(mapObject->name));
        Engine::instance().gui=previousGui;
    }
    {
        GuiRenderer commanderTreeGui;
        GuiRenderer* previousGui=Engine::instance().gui;
        Engine::instance().gui=&commanderTreeGui;
        utilityScript->execute("new GuiCommanderTree(CommanderTreeCategoryProbe) {};");
        auto* treeObject=providerEngine.findObject("CommanderTreeCategoryProbe");
        assert(treeObject);
        auto* treeControl=commanderTreeGui.soToGui(treeObject->name,nullptr);
        assert(treeControl&&treeControl->className=="GuiCommanderTree");
        utilityScript->execute("function CommanderTreeCategoryProbe::onCategoryOpen(%this, %category, %open) { $commanderTreeCategoryOpen = %category @ \":\" @ %open; }");
        VMValue categoryResult;
        assert(utilityScript->callObjectMethod(treeObject->name,"addCategory",
            {VMValue("Targets"),VMValue("Targets"),VMValue("targets")},&categoryResult));
        assert(categoryResult.toInt()==1);
        assert(utilityScript->callObjectMethod(treeObject->name,"registerEntryType",
            {VMValue("Targets"),VMValue(42),VMValue(1),VMValue(""),VMValue("255 0 0")},&categoryResult));
        assert(categoryResult.toInt()==1);
        assert(utilityScript->callObjectMethod(treeObject->name,"registerEntryType",
            {VMValue("Targets"),VMValue(42),VMValue(1),VMValue(""),VMValue("255 0 0")},&categoryResult));
        assert(categoryResult.toInt()==0);
        assert(utilityScript->callObjectMethod(treeObject->name,"openCategory",
            {VMValue("Targets"),VMValue(1)},&categoryResult));
        assert(utilityScript->getGlobal("$commanderTreeCategoryOpen").toString()=="Targets:true");
        assert(utilityScript->callObjectMethod(treeObject->name,"getNumTargets",
            {VMValue("Targets")},&categoryResult));
        assert(categoryResult.toInt()==0);
        assert(utilityScript->callObjectMethod(treeObject->name,"getNumSelectedTargets",
            {VMValue("Targets")},&categoryResult));
        assert(categoryResult.toInt()==0);
        assert(utilityScript->callObjectMethod(treeObject->name,"getTarget",
            {VMValue("Targets"),VMValue(0)},&categoryResult));
        assert(categoryResult.toInt()==-1);
        assert(utilityScript->callObjectMethod(treeObject->name,"getSelectedTarget",
            {VMValue("Targets"),VMValue(0)},&categoryResult));
        assert(categoryResult.toInt()==-1);
        assert(utilityScript->callObjectMethod(treeObject->name,"addCategory",
            {VMValue("Targets"),VMValue("Targets"),VMValue("targets")},&categoryResult));
        assert(categoryResult.toInt()==0);
        assert(utilityScript->callObjectMethod(treeObject->name,"addCategory",
            {VMValue("Bad"),VMValue("Bad"),VMValue("unknown")},&categoryResult));
        assert(categoryResult.toInt()==0);
        assert(utilityScript->callObjectMethod(treeObject->name,"reset",{}));
        assert(utilityScript->callObjectMethod(treeObject->name,"addCategory",
            {VMValue("Targets"),VMValue("Targets"),VMValue("targets")},&categoryResult));
        assert(categoryResult.toInt()==1);
        assert(providerEngine.deleteScriptObject(treeObject->name));
        Engine::instance().gui=previousGui;
    }
    {
        const auto savedMissionObjects=providerEngine.missionObjects();
        const bool wasWorldBacked=providerEngine.missionObjectsWorldBacked();
        Game* previousGame=Engine::instance().g;
        GuiRenderer* previousGui=Engine::instance().gui;
        Game editorGame;
        GuiRenderer editorGui;
        Engine::instance().g=&editorGame;
        Engine::instance().gui=&editorGui;
        providerEngine.setMissionObjects({ScriptMissionObject{0,"StaticShape","WorldEditorPlacementSource","",
            {{"position",VMValue("1 2 3")},{"rotation",VMValue("0 0 1 0")},
             {"scale",VMValue("1 1 1")},{"shapeName",VMValue("test.dts")}}}},true);
        World::WorldObject source;
        source.className="StaticShape";
        source.objectName="WorldEditorPlacementSource";
        source.pos={1,2,3};
        source.shapeName="test.dts";
        editorGame.world().addObject(source);
        World::WorldObject transformObject;
        transformObject.className="StaticShape";
        transformObject.objectName="SceneTransformProbe";
        transformObject.pos={4,5,6};
        transformObject.shapeName="test.dts";
        editorGame.world().addObject(transformObject);
        utilityScript->execute("new StaticShape(SceneTransformProbe) {};");
        auto* transformScript=providerEngine.findObject("SceneTransformProbe");
        assert(transformScript);
        utilityScript->getNatives().at("sceneobject::settransform")(
            {VMValue(transformScript->name),VMValue("9 8 7 0 0 1 1.57079632679")});
        std::string syncedTransform;
        assert(editorGame.world().getMissionObjectTransform("SceneTransformProbe",syncedTransform));
        float syncedValues[7]{};
        assert(std::sscanf(syncedTransform.c_str(),"%f %f %f %f %f %f %f",&syncedValues[0],&syncedValues[1],
                           &syncedValues[2],&syncedValues[3],&syncedValues[4],&syncedValues[5],&syncedValues[6])==7);
        assert(syncedValues[0]==9&&syncedValues[1]==8&&syncedValues[2]==7&&
               std::fabs(syncedValues[3])<1e-4f&&std::fabs(syncedValues[4])<1e-4f&&
               std::fabs(syncedValues[5]-1.0f)<1e-4f&&std::fabs(syncedValues[6]-90.0f)<1e-3f);
        utilityScript->getNatives().at("sceneobject::settransform")(
            {VMValue(transformScript->name),VMValue("4")});
        assert(editorGame.world().getMissionObjectTransform("SceneTransformProbe",syncedTransform));
        assert(std::sscanf(syncedTransform.c_str(),"%f %f %f %f %f %f %f",&syncedValues[0],&syncedValues[1],
                           &syncedValues[2],&syncedValues[3],&syncedValues[4],&syncedValues[5],&syncedValues[6])==7);
        assert(syncedValues[0]==4&&syncedValues[1]==8&&syncedValues[2]==7&&
               std::fabs(syncedValues[6]-90.0f)<1e-3f);
        assert(utilityScript->callObjectMethod(transformScript->name,"setScale",{VMValue("0 1 1")}));
        Point3F syncedScale{};
        assert(editorGame.world().getMissionObjectScale("SceneTransformProbe",syncedScale));
        assert(syncedScale.x==0&&syncedScale.y==1&&syncedScale.z==1);
        assert(utilityScript->callObjectMethod(transformScript->name,"setScale",{VMValue("2")}));
        assert(editorGame.world().getMissionObjectScale("SceneTransformProbe",syncedScale));
        assert(syncedScale.x==2&&syncedScale.y==0&&syncedScale.z==0);
        utilityScript->execute("new GameConnection(ServerConnection); ServerConnection.setControlObject(SceneTransformProbe);");
        auto* bookmarkConnection=EngineObjects::get<GameConnection>("ServerConnection");
        assert(bookmarkConnection);
        bookmarkConnection->setControlObject(providerEngine.objectKey(transformScript));
        assert(bookmarkConnection->controlObject()==providerEngine.objectKey(transformScript));
        utilityScript->execute("new GuiControl(WorldEditorPlacementProbe) {};");
        auto* editorObject=providerEngine.findObject("WorldEditorPlacementProbe");
        auto* editorControl=editorObject?editorGui.soToGui(editorObject->name,nullptr):nullptr;
        if (editorObject) editorObject->className="WorldEditor";
        if (editorControl) editorControl->className="WorldEditor";
        assert(editorObject&&editorControl&&!providerEngine.missionObjects().empty());
        assert(utilityScript->callObjectMethod(editorObject->name,"redirectConsole",{VMValue(1234)}));
        assert(editorControl->fields["worldEditorRedirectConsole"]=="1234");
        const int sourceId=providerEngine.missionObjects().front().id;
        editorGame.setFreeCamPos({11,12,13});
        editorGame.setFreeCamTarget({21,22,23});
        editorGame.setFreeCamActive(false);
        editorControl->fields["editRoot"]="SavedEditRoot";
        editorControl->fields["worldEditorSelectionCount"]="1";
        editorControl->fields["worldEditorSelection0"]=std::to_string(sourceId);
        const auto& natives=utilityScript->getNatives();
        natives.at("editmanager::setbookmark")({VMValue(editorObject->name),VMValue(3)});
        editorGame.setFreeCamPos({31,32,33});
        editorGame.setFreeCamTarget({41,42,43});
        editorGame.setFreeCamActive(true);
        utilityScript->getNatives().at("sceneobject::settransform")(
            {VMValue(transformScript->name),VMValue("100 101 102 0 0 1 0")});
        assert(editorGame.world().setMissionObjectPosition("WorldEditorPlacementSource",{31,32,33}));
        assert(editorGame.world().setMissionObjectScale("WorldEditorPlacementSource",{2,2,2}));
        editorControl->fields["editRoot"]="ChangedEditRoot";
        editorControl->fields["worldEditorSelectionCount"]="0";
        editorControl->fields.erase("worldEditorSelection0");
        natives.at("editmanager::gotobookmark")({VMValue(editorObject->name),VMValue(3)});
        assert(editorGame.getFreeCamPos().x==31&&editorGame.getFreeCamPos().y==32&&
               editorGame.getFreeCamPos().z==33&&editorGame.getFreeCamTarget().x==41&&
               editorGame.getFreeCamTarget().y==42&&editorGame.getFreeCamTarget().z==43&&
               editorGame.isFreeCamActive());
        assert(editorControl->fields["editRoot"]=="ChangedEditRoot"&&
               editorControl->fields["worldEditorSelectionCount"]=="0"&&
               !editorControl->fields.count("worldEditorSelection0"));
        Point3F restoredTransform{},restoredScale{};
        assert(editorGame.world().getMissionObjectPosition("WorldEditorPlacementSource",restoredTransform));
        assert(editorGame.world().getMissionObjectScale("WorldEditorPlacementSource",restoredScale));
        assert(restoredTransform.x==31&&restoredTransform.y==32&&restoredTransform.z==33&&
               restoredScale.x==2&&restoredScale.y==2&&restoredScale.z==2);
        assert(editorGame.world().setMissionObjectTransform("WorldEditorPlacementSource","1 2 3 0 0 1 0"));
        assert(editorGame.world().setMissionObjectScale("WorldEditorPlacementSource",{1,1,1}));
        assert(editorGame.world().getMissionObjectTransform("SceneTransformProbe",syncedTransform));
        assert(std::sscanf(syncedTransform.c_str(),"%f %f %f %f %f %f %f",&syncedValues[0],&syncedValues[1],
                           &syncedValues[2],&syncedValues[3],&syncedValues[4],&syncedValues[5],&syncedValues[6])==7);
        assert(syncedValues[0]==4&&syncedValues[1]==8&&syncedValues[2]==7&&
               std::fabs(syncedValues[6]-90.0f)<1e-3f);
        editorControl->fields["worldEditorSelectionCount"]="1";
        editorControl->fields["worldEditorSelection0"]=std::to_string(sourceId);
        VMValue result;
        assert(utilityScript->callObjectMethod(editorObject->name,"addUndoState",{}));
        assert(editorGame.world().setMissionObjectTransform("WorldEditorPlacementSource","10 20 30 0 0 1 45"));
        assert(editorGame.world().setMissionObjectScale("WorldEditorPlacementSource",{2,3,4}));
        assert(utilityScript->callObjectMethod(editorObject->name,"undo",{}));
        assert(editorGame.world().getMissionObjectPosition("WorldEditorPlacementSource",restoredTransform));
        assert(editorGame.world().getMissionObjectScale("WorldEditorPlacementSource",restoredScale));
        assert(restoredTransform.x==1&&restoredTransform.y==2&&restoredTransform.z==3&&
               restoredScale.x==1&&restoredScale.y==1&&restoredScale.z==1);
        assert(utilityScript->callObjectMethod(editorObject->name,"redo",{}));
        assert(editorGame.world().getMissionObjectPosition("WorldEditorPlacementSource",restoredTransform));
        assert(editorGame.world().getMissionObjectScale("WorldEditorPlacementSource",restoredScale));
        assert(restoredTransform.x==10&&restoredTransform.y==20&&restoredTransform.z==30&&
               restoredScale.x==2&&restoredScale.y==3&&restoredScale.z==4);
        assert(editorGame.world().setMissionObjectTransform("WorldEditorPlacementSource","1 2 3 0 0 1 0"));
        assert(editorGame.world().setMissionObjectScale("WorldEditorPlacementSource",{1,1,1}));
        assert(utilityScript->callObjectMethod(editorObject->name,"copySelection",{},&result));
        assert(result.toString().empty());
        assert(utilityScript->callObjectMethod(editorObject->name,"canPasteSelection",{},&result));
        assert(result.toInt()==1);
        editorControl->fields["dropType"]="atOrigin";
        assert(utilityScript->callObjectMethod(editorObject->name,"pasteSelection",{},&result));
        assert(result.toString().empty()&&providerEngine.missionObjects().size()==2);
        Point3F pastedPosition{};
        const std::string firstCopy=providerEngine.missionObjects().back().name;
        assert(editorGame.world().getMissionObjectPosition(firstCopy,pastedPosition));
        assert(std::fabs(pastedPosition.x)<1e-4f&&std::fabs(pastedPosition.y)<1e-4f&&
               std::fabs(pastedPosition.z)<1e-4f);
        editorControl->fields["dropType"]="atCentroid";
        assert(utilityScript->callObjectMethod(editorObject->name,"pasteSelection",{},&result));
        assert(result.toString().empty()&&providerEngine.missionObjects().size()==3);
        const std::string secondCopy=providerEngine.missionObjects().back().name;
        VMValue pastedSelectionSize;
        assert(utilityScript->callObjectMethod(editorObject->name,"getSelectionSize",{},&pastedSelectionSize));
        assert(pastedSelectionSize.toInt()==1);
        assert(editorGame.world().getMissionObjectPosition(secondCopy,pastedPosition));
        assert(std::fabs(pastedPosition.x-1.0f)<1e-4f&&std::fabs(pastedPosition.y-2.0f)<1e-4f&&
               std::fabs(pastedPosition.z-3.0f)<1e-4f);
        VMValue dropCentroidValue;
        assert(utilityScript->callObjectMethod(editorObject->name,"getSelectionCentroid",{},&dropCentroidValue));
        const std::string dropCentroidText=dropCentroidValue.toString();
        float dropCentroidX=0,dropCentroidY=0,dropCentroidZ=0;
        assert(std::sscanf(dropCentroidText.c_str(),"%f %f %f",&dropCentroidX,&dropCentroidY,&dropCentroidZ)==3);
        editorControl->fields["dropType"]="atOrigin";
        assert(utilityScript->callObjectMethod(editorObject->name,"dropSelection",{},&result));
        assert(result.toString().empty()&&providerEngine.missionObjects().size()==3);
        assert(editorGame.world().getMissionObjectPosition(secondCopy,pastedPosition));
        assert(std::fabs(pastedPosition.x-(1.0f-dropCentroidX))<1e-4f&&
               std::fabs(pastedPosition.y-(2.0f-dropCentroidY))<1e-4f&&
               std::fabs(pastedPosition.z-(3.0f-dropCentroidZ))<1e-4f);
        editorControl->fields["dropType"]="atCentroid";
        assert(utilityScript->callObjectMethod(editorObject->name,"dropSelection",{},&result));
        assert(result.toString().empty()&&providerEngine.missionObjects().size()==3);
        assert(editorGame.world().getMissionObjectPosition(secondCopy,pastedPosition));
        assert(std::fabs(pastedPosition.x-(1.0f-dropCentroidX))<1e-4f&&
               std::fabs(pastedPosition.y-(2.0f-dropCentroidY))<1e-4f&&
               std::fabs(pastedPosition.z-(3.0f-dropCentroidZ))<1e-4f);
        VMValue cameraCentroidValue;
        assert(utilityScript->callObjectMethod(editorObject->name,"getSelectionCentroid",{},&cameraCentroidValue));
        float cameraCentroid[3]{};
        assert(std::sscanf(cameraCentroidValue.toString().c_str(),"%f %f %f",
                           &cameraCentroid[0],&cameraCentroid[1],&cameraCentroid[2])==3);
        const Point3F cameraRelative{pastedPosition.x-cameraCentroid[0],pastedPosition.y-cameraCentroid[1],
                                     pastedPosition.z-cameraCentroid[2]};
        editorControl->fields["dropType"]="atCameraRot";
        assert(utilityScript->callObjectMethod(editorObject->name,"dropSelection",{},&result));
        assert(result.toString().empty()&&providerEngine.missionObjects().size()==3);
        assert(editorGame.world().getMissionObjectTransform(secondCopy,syncedTransform));
        assert(std::sscanf(syncedTransform.c_str(),"%f %f %f %f %f %f %f",&syncedValues[0],&syncedValues[1],
                           &syncedValues[2],&syncedValues[3],&syncedValues[4],&syncedValues[5],&syncedValues[6])==7);
        Point3F cameraForward{10.0f,-10.0f,10.0f};
        const float cameraDirectionLength=std::sqrt(300.0f);
        cameraForward={cameraForward.x/cameraDirectionLength,cameraForward.y/cameraDirectionLength,
                       cameraForward.z/cameraDirectionLength};
        Point3F cameraRight{cameraForward.y,-cameraForward.x,0};
        cameraRight={cameraRight.x/std::hypot(cameraRight.x,cameraRight.y),
                     cameraRight.y/std::hypot(cameraRight.x,cameraRight.y),0};
        const Point3F cameraUp{cameraRight.y*cameraForward.z,
            cameraRight.z*cameraForward.x-cameraRight.x*cameraForward.z,
            cameraRight.x*cameraForward.y-cameraRight.y*cameraForward.x};
        MatrixF cameraRotation;
        cameraRotation.m[0][0]=cameraRight.x; cameraRotation.m[0][1]=cameraForward.x; cameraRotation.m[0][2]=cameraUp.x;
        cameraRotation.m[1][0]=cameraRight.y; cameraRotation.m[1][1]=cameraForward.y; cameraRotation.m[1][2]=cameraUp.y;
        cameraRotation.m[2][0]=cameraRight.z; cameraRotation.m[2][1]=cameraForward.z; cameraRotation.m[2][2]=cameraUp.z;
        const Point3F expectedCameraPosition{31.0f,-33.0f,32.0f};
        const Point3F rotatedRelative=cameraRotation.transformNormal(cameraRelative);
        assert(std::fabs(syncedValues[0]-(expectedCameraPosition.x+rotatedRelative.x))<1e-3f&&
               std::fabs(syncedValues[1]-(expectedCameraPosition.y+rotatedRelative.y))<1e-3f&&
               std::fabs(syncedValues[2]-(expectedCameraPosition.z+rotatedRelative.z))<1e-3f);
        MatrixF cameraDroppedRotation;
        cameraDroppedRotation.setRotationAxis({syncedValues[3],syncedValues[4],syncedValues[5]},
                                                -Math::DEG2RAD(syncedValues[6]));
        const Point3F droppedForward=cameraDroppedRotation.transformNormal({0,1,0});
        assert(std::fabs(droppedForward.x-10.0f/cameraDirectionLength)<1e-3f&&
               std::fabs(droppedForward.y+10.0f/cameraDirectionLength)<1e-3f&&
               std::fabs(droppedForward.z-10.0f/cameraDirectionLength)<1e-3f);
        Point3F belowPositionBefore{};
        assert(editorGame.world().getMissionObjectPosition(secondCopy,belowPositionBefore));
        VMValue belowCentroidValue;
        assert(utilityScript->callObjectMethod(editorObject->name,"getSelectionCentroid",{},&belowCentroidValue));
        float belowCentroid[3]{};
        assert(std::sscanf(belowCentroidValue.toString().c_str(),"%f %f %f",
                           &belowCentroid[0],&belowCentroid[1],&belowCentroid[2])==3);
        editorControl->fields["dropType"]="belowCamera";
        assert(utilityScript->callObjectMethod(editorObject->name,"dropSelection",{},&result));
        assert(result.toString().empty()&&providerEngine.missionObjects().size()==3);
        assert(editorGame.world().getMissionObjectPosition(secondCopy,pastedPosition));
        assert(std::fabs(pastedPosition.x-(31.0f+belowPositionBefore.x-belowCentroid[0]))<1e-3f&&
               std::fabs(pastedPosition.y-(-33.0f+belowPositionBefore.y-belowCentroid[1]))<1e-3f&&
               std::fabs(pastedPosition.z-(17.0f+belowPositionBefore.z-belowCentroid[2]))<1e-3f);
        const std::string lockedSelectionId=editorControl->fields["worldEditorSelection0"];
        assert(utilityScript->callObjectMethod(editorObject->name,"lockSelection",{VMValue(1)}));
        assert(utilityScript->callObjectMethod(editorObject->name,"pasteSelection",{},&result));
        assert(providerEngine.missionObjects().size()==4&&
               editorControl->fields["worldEditorSelectionCount"]=="1"&&
               editorControl->fields["worldEditorSelection0"]==lockedSelectionId);
        assert(utilityScript->callObjectMethod(editorObject->name,"lockSelection",{VMValue(0)}));
        auto* runtimeCopySource=providerEngine.createEngineObject("StaticShape","RuntimeEditorCopySource");
        assert(runtimeCopySource);
        runtimeCopySource->fields["position"]=VMValue("5 6 7");
        runtimeCopySource->fields["rotation"]=VMValue("0 0 1 15");
        runtimeCopySource->fields["scale"]=VMValue("2 3 4");
        runtimeCopySource->fields["shapeName"]=VMValue("test.dts");
        runtimeCopySource->fields["editorMarker"]=VMValue(73);
        World::WorldObject runtimeCopyWorld;
        runtimeCopyWorld.className="StaticShape";
        runtimeCopyWorld.objectName=runtimeCopySource->name;
        runtimeCopyWorld.pos={5,6,7};
        runtimeCopyWorld.rot={0,0,1};
        runtimeCopyWorld.rotAngleDeg=15;
        runtimeCopyWorld.scale={2,3,4};
        runtimeCopyWorld.shapeName="test.dts";
        editorGame.world().addObject(runtimeCopyWorld);
        editorControl->fields["worldEditorSelectionCount"]="1";
        editorControl->fields["worldEditorSelection0"]=std::to_string(providerEngine.objectId(runtimeCopySource));
        assert(utilityScript->callObjectMethod(editorObject->name,"copySelection",{},&result));
        editorControl->fields["dropType"]="atOrigin";
        assert(utilityScript->callObjectMethod(editorObject->name,"pasteSelection",{},&result));
        assert(providerEngine.missionObjects().size()==5);
        const std::string runtimeCopyName=providerEngine.missionObjects().back().name;
        assert(providerEngine.missionObjects().back().fields["editorMarker"].toInt()==73);
        Point3F runtimeCopyPosition{},runtimeCopyScale{};
        assert(editorGame.world().getMissionObjectPosition(runtimeCopyName,runtimeCopyPosition));
        assert(editorGame.world().getMissionObjectScale(runtimeCopyName,runtimeCopyScale));
        assert(std::fabs(runtimeCopyPosition.x)<1e-4f&&std::fabs(runtimeCopyPosition.y)<1e-4f&&
               std::fabs(runtimeCopyPosition.z)<1e-4f&&runtimeCopyScale.x==2&&runtimeCopyScale.y==3&&runtimeCopyScale.z==4);
        assert(editorGame.world().deleteMissionObject(runtimeCopyName));
        assert(editorGame.world().deleteMissionObject(runtimeCopySource->name));
        assert(providerEngine.deleteScriptObject(runtimeCopySource->name));
        utilityScript->execute("new GuiControl(TerrainBuildMapProbe) {};");
        auto* materialMapControl=editorGui.soToGui("TerrainBuildMapProbe",nullptr);
        assert(materialMapControl);
        materialMapControl->className="TerrainEditor";
        TerrainBlock* materialMapTerrain=editorGame.world().terrain();
        assert(materialMapTerrain);
        materialMapTerrain->size=2;
        materialMapTerrain->loaded=true;
        materialMapTerrain->textureNames={"soil","stone"};
        materialMapTerrain->splatPixels0.assign(2u*2u*4u,0);
        for (size_t i=0;i<4;++i) materialMapTerrain->splatPixels0[i*4]=255;
        utilityScript->getNatives().at("terraineditor::buildmaterialmap")({VMValue("TerrainBuildMapProbe")});
        assert(materialMapControl->fields["terrainEditorMaterialMapBuilt"]=="1"&&
               materialMapControl->fields["terrainEditorMaterialMapCount"]=="2"&&
               std::fabs(std::strtof(materialMapControl->fields["terrainEditorMaterialCoverage0"].c_str(),nullptr)-1.0f)<1e-6f&&
               std::fabs(std::strtof(materialMapControl->fields["terrainEditorMaterialCoverage1"].c_str(),nullptr))<1e-6f);
        materialMapControl->fields["terrainEditorTerrain"]="Terrain";
        materialMapTerrain->worldOffset={0,0,2};
        materialMapTerrain->squareSize=1.0f;
        materialMapTerrain->heights.assign(4,0.0f);
        DTSShape emptySquareInteriorShape;
        emptySquareInteriorShape.loaded=true;
        emptySquareInteriorShape.isInterior=true;
        emptySquareInteriorShape.upConvert=false;
        emptySquareInteriorShape.interiorPlanes.push_back({{0,0,0},0.0f});
        emptySquareInteriorShape.interiorBSP.push_back({0,0x8000,0x4000});
        World::WorldObject emptySquareInterior;
        emptySquareInterior.className="InteriorInstance";
        emptySquareInterior.objectName="EmptySquareInteriorProbe";
        emptySquareInterior.shape=&emptySquareInteriorShape;
        editorGame.world().addObject(emptySquareInterior);
        utilityScript->execute("new InteriorInstance(EmptySquareInteriorProbe) {}; ");
        const auto& interiorNatives=utilityScript->getNatives();
        assert(interiorNatives.at("interiorinstance::setskinbase")(
            {VMValue("EmptySquareInteriorProbe"),VMValue("AlternateSkin")}).toString().empty());
        auto* interiorScript=providerEngine.findObject("EmptySquareInteriorProbe");
        assert(interiorScript&&interiorScript->fields["skinBase"].toString()=="AlternateSkin");
        const auto& interiorWorldObjects=editorGame.world().objects();
        const auto skinIt=std::find_if(interiorWorldObjects.begin(),interiorWorldObjects.end(),
            [](const World::WorldObject& object) { return object.objectName=="EmptySquareInteriorProbe"; });
        assert(skinIt!=interiorWorldObjects.end()&&skinIt->skinBase=="AlternateSkin");
        utilityScript->getNatives().at("terraineditor::markemptysquares")({VMValue("TerrainBuildMapProbe")});
        assert(materialMapControl->fields["terrainEditorEmptySquareCount"]=="4"&&
               materialMapTerrain->emptySquares==std::vector<uint8_t>({1,1,1,1}));
        assert(editorGame.world().deleteMissionObject("EmptySquareInteriorProbe"));
        assert(providerEngine.deleteScriptObject("EmptySquareInteriorProbe"));
        assert(editorGui.removeControl("TerrainBuildMapProbe"));
        assert(providerEngine.deleteScriptObject("TerrainBuildMapProbe"));
        assert(editorGui.removeControl(editorObject->name));
        assert(providerEngine.deleteScriptObject(editorObject->name));
        assert(providerEngine.deleteScriptObject("ServerConnection"));
        assert(providerEngine.deleteScriptObject(transformScript->name));
        providerEngine.setMissionObjects(savedMissionObjects,wasWorldBacked);
        Engine::instance().g=previousGame;
        Engine::instance().gui=previousGui;
    }
    {
        const auto savedMissionObjects=providerEngine.missionObjects();
        const bool wasWorldBacked=providerEngine.missionObjectsWorldBacked();
        providerEngine.setMissionObjects({ScriptMissionObject{0,"StaticShape","EditorCopySource","",
            {{"position",VMValue("1 2 3")},{"rotation",VMValue("0 0 1 0")},
             {"scale",VMValue("1 1 1")},{"shapeName",VMValue("test.dts")}}}},true);
        World editorWorld;
        World::WorldObject source;
        source.className="StaticShape";
        source.objectName="EditorCopySource";
        source.pos={1,2,3};
        source.shapeName="test.dts";
        editorWorld.addObject(source);
        ScriptMissionObject copy=providerEngine.missionObjects().front();
        copy.name="EditorCopyCreated";
        copy.fields["position"]=VMValue("11 12 13");
        assert(editorWorld.createMissionObjectCopy(editorWorld.objects().front(),copy));
        assert(editorWorld.objects().size()==2);
        assert(providerEngine.missionObjects().size()==2);
        Point3F copiedPosition{};
        assert(editorWorld.getMissionObjectPosition("EditorCopyCreated",copiedPosition));
        assert(copiedPosition.x==11&&copiedPosition.y==12&&copiedPosition.z==13);
        assert(editorWorld.deleteMissionObject("EditorCopyCreated"));
        assert(providerEngine.missionObjects().size()==1);
        assert(editorWorld.deleteMissionObject("EditorCopySource"));
        providerEngine.setMissionObjects(savedMissionObjects,wasWorldBacked);
    }
    {
        GuiRenderer terrainEditorGui;
        GuiRenderer* previousGui=Engine::instance().gui;
        Engine::instance().gui=&terrainEditorGui;
        utilityScript->execute("new GuiControl(TerrainEditorGuardProbe) {};");
        auto* object=providerEngine.findObject("TerrainEditorGuardProbe");
        assert(object);
        auto* control=terrainEditorGui.soToGui(object->name,nullptr);
        assert(control);
        object->className="TerrainEditor";
        control->className="TerrainEditor";
        control->fields["terrainEditorTerrain"]="TerrainGuardFixture";
        VMValue result;
        assert(utilityScript->callObjectMethod(object->name,"processAction",{VMValue("setEmpty")},&result));
        assert(utilityScript->callObjectMethod(object->name,"undo",{},&result));
        assert(utilityScript->callObjectMethod(object->name,"redo",{},&result));
        assert(utilityScript->callObjectMethod(object->name,"getNumTextures",{},&result));
        assert(result.toInt()==0);
        assert(utilityScript->callObjectMethod(object->name,"markEmptySquares",{},&result));
        assert(terrainEditorGui.removeControl(object->name));
        assert(providerEngine.deleteScriptObject(object->name));
        Engine::instance().gui=previousGui;
    }
    {
        const auto savedMissionObjects=providerEngine.missionObjects();
        const bool wasWorldBacked=providerEngine.missionObjectsWorldBacked();
        Game* previousGame=Engine::instance().g;
        Game interiorGame;
        Engine::instance().g=&interiorGame;
        providerEngine.setMissionObjects({ScriptMissionObject{0,"InteriorInstance","InteriorLightingProbe","",
            {{"interiorFile",VMValue("probe.dif")}}}},true);
        DTSShape interiorShape;
        interiorShape.loaded=true;
        interiorShape.isInterior=true;
        interiorShape.details.push_back({100.0f,-1,{}});
        interiorShape.details.push_back({50.0f,-1,{}});
        interiorShape.interiorLighting.lightNames={"LampA"};
        interiorShape.interiorLighting.lights.push_back(DIFAnimatedLight{});
        World& editorWorld=interiorGame.world();
        World::WorldObject interior;
        interior.className="InteriorInstance";
        interior.objectName="InteriorLightingProbe";
        interior.shape=&interiorShape;
        editorWorld.addObject(interior);
        int detail=-1;
        assert(editorWorld.getMissionObjectDetailLevel("InteriorLightingProbe",detail)&&detail==0);
        assert(editorWorld.setMissionObjectDetailLevel("InteriorLightingProbe",1));
        assert(editorWorld.getMissionObjectDetailLevel("InteriorLightingProbe",detail)&&detail==1);
        const auto& interiorNatives=utilityScript->getNatives();
        utilityScript->execute("new GameConnection(ServerConnection) {};");
        auto* interiorClientConnection=EngineObjects::get<GameConnection>("ServerConnection");
        assert(interiorClientConnection);
        interiorClientConnection->isServer=false;
        const size_t clientInteriorLog=Console::instance().getLog().size();
        interiorNatives.at("interiorinstance::echotriggerablelights")({VMValue("InteriorLightingProbe")});
        assert(Console::instance().getLog().size()==clientInteriorLog+1&&
               Console::instance().getLog().back().find("client objects may not receive console commands")!=std::string::npos);
        assert(providerEngine.deleteScriptObject("ServerConnection"));
        interiorNatives.at("interiorinstance::activatelight")(
            {VMValue("InteriorLightingProbe"),VMValue("LampA")});
        assert(!editorWorld.setMissionObjectInteriorLight("InteriorLightingProbe","LampA",true));
        interiorNatives.at("interiorinstance::activatelight")(
            {VMValue("InteriorLightingProbe"),VMValue("LampA")});
        assert(!editorWorld.setMissionObjectInteriorLight("InteriorLightingProbe","LampA",true));
        interiorNatives.at("interiorinstance::deactivatelight")(
            {VMValue("InteriorLightingProbe"),VMValue("LampA")});
        assert(!editorWorld.setMissionObjectInteriorLight("InteriorLightingProbe","LampA",false));
        interiorNatives.at("interiorinstance::activatelight")(
            {VMValue("InteriorLightingProbe"),VMValue("MissingLamp")});
        assert(!editorWorld.setMissionObjectInteriorLight("InteriorLightingProbe","MissingLamp",true));
        World::WaterState waterState; waterState.name="WireWater"; waterState.active=true;
        editorWorld.waterBodies.push_back(waterState);
        assert(editorWorld.toggleWaterWireframe("WireWater")&&editorWorld.waterBodies[0].wireframe);
        assert(editorWorld.toggleWaterWireframe("WireWater")&&!editorWorld.waterBodies[0].wireframe);
        assert(editorWorld.deleteMissionObject("InteriorLightingProbe"));
        providerEngine.setMissionObjects(savedMissionObjects,wasWorldBacked);
        Engine::instance().g=previousGame;
    }
    {
        const uint64_t beforeCreation = providerEngine.objectTreeRevision;
        utilityScript->execute("new SimGroup(TestTreeRevisionGroup) {};"
                               "new SimObject(TestTreeRevisionChild) {};"
                               "TestTreeRevisionGroup.add(TestTreeRevisionChild);");
        assert(providerEngine.objectTreeRevision > beforeCreation);
        auto* treeGroup = providerEngine.findObject("TestTreeRevisionGroup");
        auto* treeChild = providerEngine.findObject("TestTreeRevisionChild");
        assert(treeGroup && treeChild);
        assert(treeGroup->internals["__childCount"].toInt() == 1);
        assert(treeGroup->internals["__child0"].toString() == std::to_string(treeChild->id));
        const uint64_t beforeDeletion = providerEngine.objectTreeRevision;
        assert(providerEngine.deleteScriptObject("TestTreeRevisionGroup"));
        assert(providerEngine.objectTreeRevision > beforeDeletion);
    }
    {
        auto* field=new ScriptObject;
        field->name="ForceFieldNativeProbe";
        field->className="ForceFieldBare";
        field->engine=std::make_shared<ForceFieldBareObject>();
        providerEngine.addObject(field);
        auto* runtimeField=dynamic_cast<ForceFieldBareObject*>(field->engine.get());
        assert(runtimeField&&runtimeField->state==ForceFieldBareObject::Closed);
        assert(utilityScript->callObjectMethod(field->name,"open",{}));
        assert(runtimeField->state==ForceFieldBareObject::Opening);
        assert(utilityScript->callObjectMethod(field->name,"open",{}));
        assert(runtimeField->state==ForceFieldBareObject::Opening);
        assert(utilityScript->callObjectMethod(field->name,"close",{}));
        assert(runtimeField->state==ForceFieldBareObject::Closing);
        assert(providerEngine.deleteScriptObject(field->name));
    }
    {
        auto* trigger=new ScriptObject;
        trigger->name="TriggerObjectListProbe";
        trigger->className="Trigger";
        trigger->engine=std::make_shared<TriggerObject>();
        providerEngine.addObject(trigger);
        auto* occupant=new ScriptObject;
        occupant->name="TriggerObjectListOccupant";
        occupant->className="SimObject";
        providerEngine.addObject(occupant);
        auto* runtimeTrigger=dynamic_cast<TriggerObject*>(trigger->engine.get());
        assert(runtimeTrigger);
        runtimeTrigger->objects.push_back(occupant->name);
        VMValue result;
        assert(utilityScript->callObjectMethod(trigger->name,"getNumObjects",{},&result));
        assert(result.toInt()==1);
        assert(utilityScript->callObjectMethod(trigger->name,"getObject",{VMValue(0)},&result));
        assert(result.toInt()==providerEngine.objectId(occupant));
        assert(utilityScript->callObjectMethod(trigger->name,"getObject",{VMValue(-1)},&result));
        assert(result.toInt()==-1);
        assert(providerEngine.deleteScriptObject(trigger->name));
        assert(providerEngine.deleteScriptObject(occupant->name));
    }
    {
        // CenterPrint.cs: an indexed global after an obj.field read in the
        // same expression is still the global, not a field of that object.
        utilityScript->execute("new SimObject(TestPrintDlg) { extent = \"550 56\"; };"
                               "$TestPrintSizes[3] = 36;"
                               "function testPrintSize(%lines) {"
                               "  TestPrintDlg.extent = firstWord(TestPrintDlg.extent) @ \" \" @ $TestPrintSizes[%lines];"
                               "  $testPrintMixed = TestPrintDlg.extent @ \"|\" @ %lines @ \"|\" @ $TestPrintSizes[3]; }"
                               "testPrintSize(3);"
                               "$testPrintExtent = TestPrintDlg.extent;");
        assert(utilityScript->getGlobal("$testPrintExtent").toString() == "550 36");
        assert(utilityScript->getGlobal("$testPrintMixed").toString() == "550 36|3|36");
        // hud.cs setLineHud reads its %a0..%a3 parameters as %a[%i].
        utilityScript->execute("function testLocalIndex(%a0, %a1) { %a[2] = \"c\"; "
                               "  $testLocalIndex = %a[0] @ %a[1] @ %a2; }"
                               "testLocalIndex(\"a\", \"b\");");
        assert(utilityScript->getGlobal("$testLocalIndex").toString() == "abc");
        assert(providerEngine.deleteScriptObject("TestPrintDlg"));
    }
    {
        // GuiControl::resize / parentResized: each sizing mode against a
        // 640x480 root grown to 1280x960.
        utilityScript->execute(
            "new GuiControl(TestSizeRoot) { position = \"0 0\"; extent = \"640 480\"; };"
            "new GuiControl(TestSizeKeep) { horizSizing = \"right\"; vertSizing = \"bottom\";"
            "  position = \"10 20\"; extent = \"100 50\"; };"
            "new GuiControl(TestSizeFar) { horizSizing = \"left\"; vertSizing = \"top\";"
            "  position = \"500 400\"; extent = \"100 50\"; };"
            "new GuiControl(TestSizeFill) { horizSizing = \"width\"; vertSizing = \"height\";"
            "  position = \"8 8\"; extent = \"624 464\"; };"
            "new GuiControl(TestSizeMid) { horizSizing = \"center\"; vertSizing = \"relative\";"
            "  position = \"270 100\"; extent = \"100 40\"; };"
            "new HudNavDisplay(TestSizeNav) { position = \"0 0\"; extent = \"640 480\"; };"
            "TestSizeRoot.add(TestSizeKeep); TestSizeRoot.add(TestSizeFar); TestSizeRoot.add(TestSizeFill);"
            "TestSizeRoot.add(TestSizeMid); TestSizeRoot.add(TestSizeNav);");
        GuiRenderer gui;
        gui.refresh();
        GuiControl* root = gui.findControl("TestSizeRoot");
        assert(root && root->children.size() == 5);
        GuiRenderer::resizeControl(root, 0, 0, 1280, 960);
        auto bounds = [&](const char* name) {
            const GuiControl* c = gui.findControl(name);
            assert(c);
            return std::array<int, 4>{(int)c->posX, (int)c->posY, (int)c->extentX, (int)c->extentY};
        };
        assert((bounds("TestSizeKeep") == std::array<int, 4>{10, 20, 100, 50}));
        assert((bounds("TestSizeFar") == std::array<int, 4>{1140, 880, 100, 50}));
        assert((bounds("TestSizeFill") == std::array<int, 4>{8, 8, 1264, 944}));
        assert((bounds("TestSizeMid") == std::array<int, 4>{590, 200, 100, 80}));
        assert((bounds("TestSizeNav") == std::array<int, 4>{0, 0, 1280, 960}));
        utilityScript->execute("$testSizeFar = TestSizeFar.extent @ \"|\" @ TestSizeFar.position;");
        assert(utilityScript->getGlobal("$testSizeFar").toString() == "100 50|1140 880");
        for (const char* name : {"TestSizeKeep", "TestSizeFar", "TestSizeFill", "TestSizeMid",
                                 "TestSizeNav", "TestSizeRoot"})
            providerEngine.deleteScriptObject(name);
    }
    utilityScript->execute("new GuiCanvas(TestExtentCanvas) { extent = \"800 600\"; };"
                           "new GuiButtonCtrl(TestCloseButton) { position = \"758 7\"; extent = \"35 22\"; };"
                           "new ShellRadioButton(TestRadioLight) { extent = \"80 30\"; };"
                           "new ShellRadioButton(TestRadioMedium) { extent = \"80 30\"; };"
                           "new ShellRadioButton(TestRadioHeavy) { extent = \"80 30\"; };"
                           "TestExtentCanvas.add(TestCloseButton); TestExtentCanvas.add(TestRadioLight);"
                           "TestExtentCanvas.add(TestRadioMedium); TestExtentCanvas.add(TestRadioHeavy);");
    {
        GuiRenderer gui;
        gui.refresh();
        const auto* close = gui.findControl("TestCloseButton");
        assert(close && close->extentX == 35.0f && close->extentY == 22.0f);
        const auto* radioParent = gui.findControl("TestExtentCanvas");
        assert(radioParent && radioParent->children.size() == 4);
        assert(radioParent->children[1]->name == "TestRadioLight");
        assert(radioParent->children[2]->name == "TestRadioMedium");
        assert(radioParent->children[3]->name == "TestRadioHeavy");
        assert(gui.soToGui("TestExtentCanvas", nullptr) == gui.findControl("TestExtentCanvas"));
    }
    {
        // A ShellFancyArray list (headerBitmap, rowHeight 19): a click picks
        // the row drawn under it, below the 16px column header.
        utilityScript->execute(
            "new ShellFancyTextList(TestFancyList) { position = \"100 50\"; extent = \"300 200\";"
            "  headerBitmap = \"gui/server_tabs\"; rowHeight = \"19\"; };"
            "TestExtentCanvas.add(TestFancyList);");
        GuiRenderer gui;
        gui.refresh();
        GuiControl* list = gui.findControl("TestFancyList");
        assert(list);
        list->listColumns.push_back({0, "Name", 300, 300, 300, ""});
        for (int i = 0; i < 6; ++i) {
            list->listRows.push_back("row" + std::to_string(i));
            list->listRowIds.push_back(i);
        }
        gui.handleInput(150, 50 + 8, true);                // the header
        assert(list->selectedRow == -1);
        gui.handleInput(150, 50 + 16 + 3, true);           // first row
        assert(list->selectedRow == 0);
        gui.handleInput(150, 50 + 16 + 19 * 2 + 10, true); // third row
        assert(list->selectedRow == 2);
        providerEngine.deleteScriptObject("TestFancyList");
    }
    {
        // Stock lobby vote entries are action links: the selected row's id
        // must be available to lobbyVote before the list's altCommand runs.
        utilityScript->execute(
            "function lobbyVote() { $lobbyVoteClicked = LobbyVoteMenu.getSelectedId(); }"
            "new ShellTextList(LobbyVoteMenu) { position = \"100 50\"; extent = \"300 100\";"
            " altCommand = \"lobbyVote();\"; }; TestExtentCanvas.add(LobbyVoteMenu);");
        GuiRenderer gui;
        GuiRenderer* previousGui = Engine::instance().gui;
        Engine::instance().gui = &gui;
        gui.refresh();
        auto* list = gui.findControl("LobbyVoteMenu");
        assert(list);
        list->listRows = {"Change mission", "Observer"};
        list->listRowIds = {17, 24};
        assert(gui.handleInput(110, 52, true));
        assert(list->selectedRow == 0);
        assert(utilityScript->getGlobal("$lobbyVoteClicked").toInt() == 17);
        assert(gui.handleInput(110, 72, true));
        assert(list->selectedRow == 1);
        assert(utilityScript->getGlobal("$lobbyVoteClicked").toInt() == 24);
        Engine::instance().gui = previousGui;
        assert(providerEngine.deleteScriptObject("LobbyVoteMenu"));
    }
    for (const char* name : {"TestRadioLight", "TestRadioMedium", "TestRadioHeavy",
                             "TestCloseButton", "TestExtentCanvas"})
        assert(providerEngine.deleteScriptObject(name));
    assert(std::abs(utilityScript->callFunction("mAtan", {VMValue(1.0), VMValue(0.0)}).toFloat() -
                    1.5707963f) < 1e-5f);
    assert(utilityScript->callFunction("mRound", {VMValue(-1.5)}).toInt() == -2);
    assert(utilityScript->callFunction("mClampI", {VMValue(9), VMValue(0), VMValue(3)}).toInt() == 3);
    assert(utilityScript->callFunction("mClampF", {VMValue(-1.0), VMValue(3.0), VMValue(0.0)}).toFloat() == 0.0f);
    assert(utilityScript->callFunction("mFloatLength", {}).toFloat() == 0.0f);
    assert(utilityScript->callFunction("mFloatLength", {VMValue(12.3456), VMValue(2)}).toFloat() == 12.35f);
    // Retail has only Sky::setWindVelocity / getWindVelocity: as global
    // functions they are unknown commands.
    assert(!utilityScript->isFunction("setWindVelocity") && !utilityScript->isFunction("getWindVelocity"));
    assert(utilityScript->callFunction("setWindVelocity", {VMValue("1 2 3")}).toString().empty());
    assert(utilityScript->callFunction("VectorCross", {VMValue("1 0 0"), VMValue("0 1 0")}).toString() == "0 0 1");
    // game/banList.cc: bans by unique id; an absolute time already past is
    // not added.
    utilityScript->execute("BanList::add(5, \"IP:1.2.3.4:28000\", 60); $ban5 = BanList::isBanned(5, \"\");"
                           "$ban6 = BanList::isBanned(6, \"IP:1.2.3.4:28000\"); BanList::removeBan(5, \"\");"
                           "$ban5after = BanList::isBanned(5, \"\"); BanList::addAbsolute(7, \"IP:1.2.3.4:1\", 1);"
                           "$ban7 = BanList::isBanned(7, \"\");");
    assert(utilityScript->getGlobal("$ban5").toInt() == 1 && utilityScript->getGlobal("$ban6").toInt() == 0 &&
           utilityScript->getGlobal("$ban5after").toInt() == 0 && utilityScript->getGlobal("$ban7").toInt() == 0);
    {
        const std::string oldOutputDir=Console::instance().getStringVariable("outputDir","");
        const std::string oldModPath=Console::instance().getStringVariable("modPath","base");
        const auto outputDir=scratch.path / "ban-export";
        std::filesystem::create_directories(outputDir);
        Console::instance().setVariable("outputDir",outputDir.string().c_str());
        Console::instance().setVariable("modPath","base");
        utilityScript->execute("BanList::addAbsolute(8, \"IP:1.2.3.4:28000\", 0); BanList::export(\"bans.cs\");");
        std::ifstream exported(outputDir/"base/bans.cs",std::ios::binary);
        const std::string script((std::istreambuf_iterator<char>(exported)),{});
        assert(script.find("BanList::addAbsolute(8, \"IP:1.2.3.4:*\", 0);\r\n")!=std::string::npos);
        utilityScript->execute("BanList::removeBan(8, \"\");");
        Console::instance().setVariable("outputDir",oldOutputDir.c_str());
        Console::instance().setVariable("modPath",oldModPath.c_str());
        std::filesystem::remove_all(outputDir);
    }
    // GameConnection::setBlackOut: no time sets the level at once; a timed
    // fade starts from the other extreme.
    {
        GameConnection blackOut;
        blackOut.setBlackOut(true, 0);
        assert(blackOut.getBlackOut() == 1.0f);
        blackOut.setBlackOut(false, 4000);
        assert(blackOut.getBlackOut() > 0.9f);
        blackOut.setBlackOut(false, 0);
        assert(blackOut.getBlackOut() == 0.0f);
    }
    // setBeaconNames: the HUD's beacon labels by type, shipped defaults
    // until the server sends its own.
    assert(beaconName(2) == "Bomb Target");
    utilityScript->execute("setBeaconNames(\"T\", \"M\", \"V\");");
    assert(beaconName(0) == "T" && beaconName(1) == "M" && beaconName(2) == "V");
    utilityScript->execute("setBeaconNames(\"Target Beacon\", \"Marker Beacon\", \"Bomb Target\");");
    // MissionArea::getArea / setArea.
    const auto missionAreaBefore=Engine::instance().hasGame()
        ?Engine::instance().game().world().missionArea:World::MissionAreaParams{};
    utilityScript->execute("new MissionArea(TestArea) { area = \"-512 -256 1024 768\"; };"
                           "$areaBefore = TestArea.getArea(); TestArea.setArea(1, 2, 3, 4); $areaAfter = TestArea.getArea();"
                           "TestArea.delete();");
    assert(utilityScript->getGlobal("$areaBefore").toString() == "-512 -256 1024 768");
    assert(utilityScript->getGlobal("$areaAfter").toString() == "1 2 3 4");
    if (Engine::instance().hasGame()) {
        auto& missionArea=Engine::instance().game().world().missionArea;
        assert(missionArea.valid&&missionArea.x==1.0f&&missionArea.z==-2.0f&&
               missionArea.width==3.0f&&missionArea.height==4.0f);
        missionArea=missionAreaBefore;
    }
    // A bare identifier is a constant operand inside an argument
    // expression, a string literal only as the whole argument.
    utilityScript->execute("$bareDiv = isObject(NoSuchGroup/NoChild); $bareCat = strlen(abc @ def); $bareArg = strlen(abc);");
    assert(utilityScript->getGlobal("$bareDiv").toInt() == 0 && utilityScript->getGlobal("$bareCat").toInt() == 6 &&
           utilityScript->getGlobal("$bareArg").toInt() == 3);
    utilityScript->callFunction("setRandomSeed", {VMValue(7)});
    const int firstRandom = utilityScript->callFunction("getRandom", {VMValue(-3), VMValue(3)}).toInt();
    assert(firstRandom >= -3 && firstRandom <= 3);
    assert(utilityScript->callFunction("getRandom", {VMValue(INT32_MIN), VMValue(INT32_MAX)}).toInt() >= INT32_MIN);
    const int realTime = utilityScript->callFunction("getRealTime", {}).toInt();
    assert(realTime != 0);
    assert(utilityScript->callFunction("getSimTime", {}).toInt() >= 0);
    {
        // A tick callback may delete a later object or create a replacement.
        // New objects start ticking on the next pass, even if a name is reused.
        struct TickProbe : EngineObject {
            bool processesTicks() const override { return true; }
        };
        utilityScript->execute("new SimObject(TickFirst); new SimObject(TickDeleted);"
                               "new SimObject(TickRenamed);");
        for (const char* name : {"TickFirst", "TickDeleted", "TickRenamed"}) {
            auto* object = providerEngine.findObject(name);
            assert(object);
            object->engine = std::make_shared<TickProbe>();
            object->engine->script = object;
        }
        const int firstId = providerEngine.findObject("TickFirst")->id;
        const int deletedId = providerEngine.findObject("TickDeleted")->id;
        const int renamedId = providerEngine.findObject("TickRenamed")->id;
        std::vector<int> visited;
        EngineObjects::forEachTicking([&](EngineObject& object) {
            visited.push_back(object.script->id);
            if (object.script->id != firstId) return;
            assert(providerEngine.deleteScriptObject("TickDeleted"));
            utilityScript->execute("new SimObject(TickDeleted); TickRenamed.setName(TickMoved);");
            auto* replacement = providerEngine.findObject("TickDeleted");
            replacement->engine = std::make_shared<TickProbe>();
            replacement->engine->script = replacement;
        });
        assert((visited == std::vector<int>{firstId, renamedId}));
        const int replacementId = providerEngine.findObject("TickDeleted")->id;
        assert(replacementId != deletedId);
        visited.clear();
        EngineObjects::forEachTicking([&](EngineObject& object) {
            visited.push_back(object.script->id);
        });
        assert((visited == std::vector<int>{firstId, renamedId, replacementId}));
        for (const char* name : {"TickFirst", "TickDeleted", "TickMoved"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        struct MoveProbe : GameBase {
            int processed = 0;
            std::function<void()> onMove;
            void processMove(const ClientMoveIn*) override {
                ++processed;
                if (onMove) onMove();
            }
        };
        struct MoveConnection : GameConnection {
            std::function<void()> onGetMoves;
            void getMoveList() override { if (onGetMoves) onGetMoves(); }
        };
        utilityScript->execute("new SimObject(TickControlled); new GameConnection(TickConnection);");
        auto* actorScript = providerEngine.findObject("TickControlled");
        auto actor = std::make_shared<MoveProbe>();
        actorScript->engine = actor;
        actor->script = actorScript;
        auto* connectionScript = providerEngine.findObject("TickConnection");
        auto connection = std::make_shared<MoveConnection>();
        connectionScript->engine = connection;
        connection->script = connectionScript;
        connection->setControlObject(providerEngine.objectKey(actorScript));
        connection->moves.push_back(ClientMoveIn{});
        connection->onGetMoves = [&] { assert(providerEngine.deleteScriptObject("TickControlled")); };
        SimState::advanceServer(0.0);
        SimState::advanceServer(0.033);
        assert(actor->processed == 0 && connection->moves.size() == 1);

        // Deleting the connection during a move must not consume more moves.
        utilityScript->execute("new SimObject(TickControlled);");
        actorScript = providerEngine.findObject("TickControlled");
        actor = std::make_shared<MoveProbe>();
        actorScript->engine = actor;
        actor->script = actorScript;
        connection->onGetMoves = nullptr;
        connection->setControlObject({});
        connection->setControlObject(providerEngine.objectKey(actorScript));
        connection->moves.push_back(ClientMoveIn{});
        actor->onMove = [&] { assert(providerEngine.deleteScriptObject("TickConnection")); };
        SimState::advanceServer(0.065);
        assert(actor->processed == 1 && connection->moves.size() == 1);
        assert(providerEngine.deleteScriptObject("TickControlled"));
    }
    {
        // A trigger callback can delete both itself and another overlapping
        // trigger. The remaining candidate list must not contain live pointers.
        utilityScript->execute("datablock TriggerData(DeleteTriggerData) {};"
                               "function DeleteTriggerData::onEnterTrigger(%data, %trigger, %object) {"
                               "  $deleteTriggerCalls++; FirstDeleteTrigger.delete(); SecondDeleteTrigger.delete(); }"
                               "new Trigger(FirstDeleteTrigger) { dataBlock = DeleteTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new Trigger(SecondDeleteTrigger) { dataBlock = DeleteTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new StaticShape(DeleteTriggerSubject); $deleteTriggerCalls = 0;");
        auto* subject = EngineObjects::get<ShapeBase>("DeleteTriggerSubject");
        assert(subject);
        float lo[3], hi[3];
        subject->worldBox(lo, hi);
        triggersPotentialEnter(subject->handle(), lo, hi);
        assert(utilityScript->getGlobal("$deleteTriggerCalls").toInt() == 1);
        assert(!providerEngine.findObject("FirstDeleteTrigger"));
        assert(!providerEngine.findObject("SecondDeleteTrigger"));
        assert(providerEngine.deleteScriptObject("DeleteTriggerSubject"));
        utilityScript->execute("datablock TriggerData(LeaveDeleteTriggerData) { tickPeriodMS = 0; };"
                               "function LeaveDeleteTriggerData::onEnterTrigger(%data, %trigger, %object) {}"
                               "function LeaveDeleteTriggerData::onLeaveTrigger(%data, %trigger, %object) {"
                               "  $leaveDeleteCalls++; %trigger.delete(); }"
                               "function LeaveDeleteTriggerData::onTickTrigger(%data, %trigger) { $afterLeaveTicks++; }"
                               "new Trigger(LeaveDeleteTrigger) { dataBlock = LeaveDeleteTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new StaticShape(LeaveDeleteFirst); new StaticShape(LeaveDeleteSecond);"
                               "$leaveDeleteCalls = 0; $afterLeaveTicks = 0;");
        auto* triggerScript = providerEngine.findObject("LeaveDeleteTrigger");
        auto triggerState = triggerScript->engine;
        auto* trigger = dynamic_cast<TriggerObject*>(triggerState.get());
        assert(trigger);
        trigger->potentialEnterObject(EngineObjects::get<ShapeBase>("LeaveDeleteFirst")->handle());
        trigger->potentialEnterObject(EngineObjects::get<ShapeBase>("LeaveDeleteSecond")->handle());
        assert(trigger->objects.size() == 2);
        auto* leaving = EngineObjects::get<ShapeBase>("LeaveDeleteSecond");
        leaving->transform[3] = leaving->transform[7] = leaving->transform[11] = 100.0f;
        trigger->processTick();
        trigger->processTick();
        assert(utilityScript->getGlobal("$leaveDeleteCalls").toInt() == 1);
        assert(utilityScript->getGlobal("$afterLeaveTicks").toInt() == 0);
        assert(!providerEngine.findObject("LeaveDeleteTrigger"));
        for (const char* name : {"LeaveDeleteFirst", "LeaveDeleteSecond"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        utilityScript->execute("new SimGroup(TriggerDefaultCallbackGroup) {"
                               "new SimObject(TriggerDefaultCallbackMember) {};"
                               "new Trigger(TriggerDefaultCallbackProbe) {}; };"
                               "function TriggerDefaultCallbackMember::onTrigger(%this, %trigger, %enter) {"
                               "  $defaultTriggerEvent = %trigger @ \":\" @ %enter; }"
                               "function TriggerDefaultCallbackMember::onTriggerTick(%this, %trigger) {"
                               "  $defaultTriggerTick = %trigger; }");
        const auto& triggerNatives=utilityScript->getNatives();
        // As the engine calls it: (datablock, trigger, object).
        triggerNatives.at("triggerdata::onentertrigger")(
            {VMValue("TriggerDefaultData"),VMValue("TriggerDefaultCallbackProbe"),
             VMValue("TriggerDefaultCallbackMember")});
        assert(utilityScript->getGlobal("$defaultTriggerEvent").toString()=="TriggerDefaultCallbackProbe:1");
        // As the engine calls it: (datablock, trigger, object).
        triggerNatives.at("triggerdata::onleavetrigger")(
            {VMValue("TriggerDefaultData"),VMValue("TriggerDefaultCallbackProbe"),
             VMValue("TriggerDefaultCallbackMember")});
        assert(utilityScript->getGlobal("$defaultTriggerEvent").toString()=="TriggerDefaultCallbackProbe:0");
        triggerNatives.at("triggerdata::onticktrigger")(
            {VMValue("TriggerDefaultData"),VMValue("TriggerDefaultCallbackProbe")});
        assert(utilityScript->getGlobal("$defaultTriggerTick").toString()=="TriggerDefaultCallbackProbe");
        assert(providerEngine.deleteScriptObject("TriggerDefaultCallbackGroup"));
    }
    {
        // Control links are object relationships, not names that can be
        // inherited by a replacement after either endpoint is deleted.
        utilityScript->execute("new Camera(RemovedControl); new GameConnection(RemovedController);");
        auto* actor = EngineObjects::get<GameBase>("RemovedControl");
        auto* connection = EngineObjects::get<GameConnection>("RemovedController");
        assert(actor && connection);
        connection->setControlObject(providerEngine.objectKey(actor->script));
        assert(!actor->controllingClient.empty());
        assert(providerEngine.deleteScriptObject("RemovedControl"));
        assert(connection->controlObject().empty());
        utilityScript->execute("new Camera(RemovedControl);");
        actor = EngineObjects::get<GameBase>("RemovedControl");
        connection->setControlObject(providerEngine.objectKey(actor->script));
        assert(!actor->controllingClient.empty());
        assert(providerEngine.deleteScriptObject("RemovedController"));
        assert(actor->controllingClient.empty());
        assert(providerEngine.deleteScriptObject("RemovedControl"));
    }
    {
        // Net GameConnection::setControlObject detaches an object from the
        // Player driving it before assigning the new client's control link.
        utilityScript->execute("new Player(TransferDriver); new Turret(TransferControl);");
        auto* driver = EngineObjects::get<PlayerObject>("TransferDriver");
        auto* controlled = EngineObjects::get<ShapeBase>("TransferControl");
        assert(driver && controlled);
        driver->setControlObject(providerEngine.objectKey(controlled->script));
        assert(driver->controlObject == providerEngine.objectKey(controlled->script));
        utilityScript->execute("new GameConnection(TransferConnection);");
        auto* connection = EngineObjects::get<GameConnection>("TransferConnection");
        assert(connection);
        connection->setControlObject(providerEngine.objectKey(controlled->script));
        assert(driver->controlObject.empty());
        assert(connection->controlObject() == providerEngine.objectKey(controlled->script));
        assert(controlled->controllingObject.empty());
        assert(providerEngine.deleteScriptObject("TransferConnection"));
        for (const char* name : {"TransferDriver", "TransferControl"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        // A disabled player forwards T2's non-null NullMove to its control
        // object, clearing trigger state instead of leaving the previous move held.
        utilityScript->execute("new Player(DisabledMoveDriver); new StaticShape(DisabledMoveControl);");
        auto* driver=EngineObjects::get<PlayerObject>("DisabledMoveDriver");
        auto* control=EngineObjects::get<ShapeBase>("DisabledMoveControl");
        assert(driver&&control);
        driver->setControlObject(providerEngine.objectKey(control->script));
        driver->damageState=ShapeBase::Disabled;
        control->trigger[0]=true;
        ClientMoveIn disabledMove{};
        disabledMove.trigger[0]=true;
        driver->processMove(&disabledMove);
        assert(!control->trigger[0]);
        driver->damageState=ShapeBase::Enabled;
        control->trigger[1]=true;
        driver->trigger[1]=true;
        driver->processMove(nullptr);
        assert(!control->trigger[1]&&!driver->trigger[1]);
        for (const char* name : {"DisabledMoveDriver","DisabledMoveControl"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        utilityScript->execute("new Player(DeleteDriver); new Turret(DeleteDrivenObject);");
        auto* driver = EngineObjects::get<PlayerObject>("DeleteDriver");
        auto* driven = EngineObjects::get<ShapeBase>("DeleteDrivenObject");
        assert(driver && driven);
        driver->setControlObject(providerEngine.objectKey(driven->script));
        assert(providerEngine.deleteScriptObject("DeleteDriver"));
        assert(driven->controllingObject.empty() && driven->controllingClient.empty());
        utilityScript->execute("new Player(DeleteDriver); DeleteDriver.setControlObject(DeleteDrivenObject);");
        driver = EngineObjects::get<PlayerObject>("DeleteDriver");
        assert(driver && !driver->controlObject.empty());
        assert(providerEngine.deleteScriptObject("DeleteDrivenObject"));
        assert(driver->controlObject.empty());
        assert(providerEngine.deleteScriptObject("DeleteDriver"));
    }
    {
        utilityScript->execute("datablock TriggerData(NotifyTriggerData) { tickPeriodMS = 0; };"
                               "function NotifyTriggerData::onEnterTrigger(%data, %trigger, %object) {}"
                               "function NotifyTriggerData::onLeaveTrigger(%data, %trigger, %object) {"
                               "  $notifyLeaves++; $notifyGone = %object; }"
                               "new Trigger(NotifyTrigger) { dataBlock = NotifyTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new StaticShape(NotifyOccupant); $notifyLeaves = 0;");
        auto* trigger = EngineObjects::get<TriggerObject>("NotifyTrigger");
        auto* occupant = EngineObjects::get<ShapeBase>("NotifyOccupant");
        assert(trigger && occupant);
        const int occupantId = occupant->script->id;
        trigger->potentialEnterObject(occupant->handle());
        assert(trigger->objects.size() == 1);
        assert(providerEngine.deleteScriptObject("NotifyOccupant"));
        assert(trigger->objects.empty());
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 1);
        assert(utilityScript->getGlobal("$notifyGone").toInt() == occupantId);
        utilityScript->execute("new StaticShape(NotifyOccupant);");
        occupant = EngineObjects::get<ShapeBase>("NotifyOccupant");
        trigger->potentialEnterObject(occupant->handle());
        occupant->transform[3] = 100.0f;
        trigger->processTick();
        trigger->processTick();
        assert(trigger->objects.empty());
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 2);
        assert(providerEngine.deleteScriptObject("NotifyOccupant"));
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 2); // notification cleared on exit

        // Deleting another occupant inside a leave callback changes the list
        // reentrantly; each occupant must leave exactly once.
        utilityScript->execute("function NotifyTriggerData::onLeaveTrigger(%data, %trigger, %object) {"
                               "  $notifyLeaves++; NotifyFirst.delete(); }"
                               "new StaticShape(NotifyFirst); new StaticShape(NotifySecond);"
                               "$notifyLeaves = 0;");
        trigger->potentialEnterObject(EngineObjects::get<ShapeBase>("NotifyFirst")->handle());
        occupant = EngineObjects::get<ShapeBase>("NotifySecond");
        trigger->potentialEnterObject(occupant->handle());
        occupant->transform[3] = 100.0f;
        trigger->processTick();
        trigger->processTick();
        assert(trigger->objects.empty());
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 2);
        assert(providerEngine.deleteScriptObject("NotifySecond"));
        assert(providerEngine.deleteScriptObject("NotifyTrigger"));
    }
    {
        // A thin slanted trigger crosses the player's world box, while its
        // centre and all sampled box corners are outside the trigger volume.
        utilityScript->execute("datablock PlayerData(SlantTriggerArmor) { maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                               "datablock TriggerData(SlantTriggerData) {};"
                               "new Player(SlantTriggerActor) { dataBlock = SlantTriggerArmor; position = \"0 1.76 0\"; };"
                               "new Trigger(SlantTrigger) { dataBlock = SlantTriggerData;"
                               " polyhedron = \"-6 -0.76 -1 8 4 0 0.08 -0.16 0 0 0 4\"; };");
        auto* actor = EngineObjects::get<ShapeBase>("SlantTriggerActor");
        auto* trigger = EngineObjects::get<TriggerObject>("SlantTrigger");
        assert(actor && trigger);
        trigger->potentialEnterObject(actor->handle());
        assert(trigger->objects.size() == 1);
        assert(providerEngine.deleteScriptObject("SlantTrigger"));
        assert(providerEngine.deleteScriptObject("SlantTriggerActor"));
    }
    int velocityId = 0;
    Point3F velocity{};
    providerEngine.setVelocityMutationProvider([&](int id, const Point3F& value) {
        velocityId = id;
        velocity = value;
        return true;
    });
    assert(providerEngine.mutateVelocity(7, {1.0f, 2.0f, 3.0f}));
    assert(velocityId == 7 && velocity.z == 3.0f);
    int operation = 0;
    std::string threadValue;
    providerEngine.setThreadMutationProvider([&](int id, int slot, int op, const std::string& value) {
        assert(id == 7 && slot == 2);
        operation = op;
        threadValue = value;
        return true;
    });
    assert(providerEngine.mutateThread(7, 2, 1, "run"));
    assert(operation == 1 && threadValue == "run");
    providerEngine.setVelocityMutationProvider(nullptr);
    providerEngine.setThreadMutationProvider(nullptr);
    assert(!providerEngine.mutateVelocity(7, {}));
    assert(!providerEngine.mutateThread(7, 0, 1, "run"));

    World objectiveWorld;
    World::WorldObject transformable;
    transformable.className = "StaticShape";
    transformable.objectName = "Transformable";
    transformable.pos = {1.25f, -2.5f, 3.75f};
    transformable.rot = {0.0f, 0.7071f, 0.0f};
    transformable.rotAngleDeg = 90.0f;
    objectiveWorld.addObject(transformable);
    std::string transform;
    assert(objectiveWorld.getMissionObjectTransform("Transformable", transform));
    assert(transform == "1.25 -2.5 3.75 0 0.7071 0 90");
    assert(objectiveWorld.setMissionObjectTransform(
        "Transformable", "4 5 6 1 0 0 45"));
    assert(!objectiveWorld.setMissionObjectTransform(
        "Transformable", "4 5 6 1 0 0 45 trailing"));
    assert(!objectiveWorld.setMissionObjectTransform(
        "Transformable", "4 5 6 1 0 0"));
    assert(objectiveWorld.getMissionObjectTransform("Transformable", transform));
    assert(transform == "4 5 6 1 0 0 45");
    Point3F position;
    assert(objectiveWorld.setMissionObjectPosition("Transformable", {7, 8, 9}));
    assert(objectiveWorld.getMissionObjectPosition("Transformable", position));
    assert(position.x == 7.0f && position.y == 8.0f && position.z == 9.0f);
    Point3F axis;
    float angle = 0.0f;
    assert(objectiveWorld.setMissionObjectRotation("Transformable", {0, 1, 0}, 135.0f));
    assert(objectiveWorld.getMissionObjectRotation("Transformable", axis, angle));
    assert(axis.y == 1.0f && angle == 135.0f);
    Point3F scale;
    assert(objectiveWorld.setMissionObjectScale("Transformable", {2, 3, 4}));
    assert(objectiveWorld.getMissionObjectScale("Transformable", scale));
    assert(scale.x == 2.0f && scale.y == 3.0f && scale.z == 4.0f);
    assert(!objectiveWorld.setMissionObjectScale("Transformable", {0, 1, 1}));

    World::WorldObject camera;
    camera.className = "Camera";
    camera.objectName = "MissionCamera";
    objectiveWorld.addObject(camera);
    providerEngine.setMissionObjects({
        ScriptMissionObject{0, "Camera", "MissionCamera", "", {}}
    });
    assert(objectiveWorld.getMissionObjectTransform("MissionCamera", transform));
    // Mission objects carry dynamic SimObject ids; a numeric handle resolves.
    const std::string cameraId = std::to_string(providerEngine.missionObjects().front().id);
    assert(providerEngine.missionObjects().front().id >= 1027);
    assert(objectiveWorld.setMissionObjectPosition(cameraId, {1, 2, 3}));
    assert(objectiveWorld.setMissionObjectPosition("MissionCamera", {1, 2, 3}));
    assert(objectiveWorld.getMissionObjectPosition("MissionCamera", position));
    assert(position.x == 1.0f && position.y == 2.0f && position.z == 3.0f);
    World::WorldObject vehicle;
    vehicle.className = "Vehicle";
    vehicle.objectName = "ImageVehicle";
    vehicle.mountedImages[2] = "RepairImage";
    objectiveWorld.addObject(vehicle);
    std::string image;
    assert(objectiveWorld.getMissionObjectImage("ImageVehicle", 2, image));
    assert(image == "RepairImage");
    assert(!objectiveWorld.getMissionObjectImage("Transformable", 2, image));

    Connection snapshotClient;
    bool targetAssigned = false;
    uint16_t assignedTarget = 0;
    snapshotClient.setTargetControlCallback([&](bool hasTarget, uint16_t targetId,
                                        bool hasPosition, const V12Vec3& position,
                                        bool assign) {
        targetAssigned = hasTarget && assign;
        assignedTarget = targetId;
        (void)hasPosition;
        (void)position;
    });
    std::vector<uint16_t> restoredTargets;
    bool ghostsRestored = false;
    snapshotClient.setGhostCallback([&](const V12::GhostUpdate&, const V12::PlayerGhostState*) {
        ghostsRestored = true;
    });
    snapshotClient.setTargetCallback([&](const V12::ServerEvent::TargetInfo* target, uint16_t id) {
        assert(ghostsRestored);
        if (target && target->hasName) restoredTargets.push_back(id);
    });
    Connection::ObserverSnapshot seeded;
    seeded.missionCrc = 0x12345678;
    seeded.hasCameraFov = true;
    seeded.cameraFov = 92;
    seeded.controlGhost = 12;
    seeded.controlAssigned = true;
    seeded.playerSensorGroup = 3;
    seeded.sensorGroupColors[{3, 1u << 5}] = 0xff00ff00u;
    seeded.sensorGroupColors[{3, 1u << 6}] = 0u; // valid color, not missing
    seeded.ghostClasses.emplace_back(12, 25);
    seeded.ghostClasses.emplace_back(44, 20);
    seeded.players.emplace_back(12, V12::PlayerGhostState{});
    seeded.players.back().second.hasDatablock = true;
    seeded.players.back().second.datablockId = 77;
    seeded.targets.push_back(V12::ServerEvent::TargetInfo{12, true, false, false,
        false, false, "ObserverTarget"});
    V12::DecodedDataBlock audioData;
    audioData.audioFilename = "audio/environment_loop";
    audioData.audioEnvironmentRef = 17;
    seeded.datablocks.emplace(77, audioData);
    assert(snapshotClient.seedObserverSnapshot(seeded));
    assert(targetAssigned && assignedTarget == 12);
    assert(snapshotClient.observerSensorGroup() == 3 && snapshotClient.observerControlGhost() == 12);
    assert(snapshotClient.observerSensorColor(3, 1u << 5) == 0xff00ff00u);
    assert(snapshotClient.observerSensorColor(3, 1u << 6) == 0u);
    assert(!snapshotClient.observerSensorColor(3, 1u << 7));
    assert(!snapshotClient.observerSensorColor(5, 1u << 5));
    const auto restored = snapshotClient.observerSnapshot();
    assert(restored.missionCrc == 0x12345678 && restored.hasCameraFov && restored.cameraFov == 92);
    assert(restored.controlAssigned && restored.controlGhost == 12);
    assert(restored.ghostClasses.size() == 2 && restored.ghostClasses[1] == std::pair<uint16_t, uint16_t>(44, 20));
    assert(restored.datablocks.at(77).audioEnvironmentRef == 17);
    assert(restoredTargets == std::vector<uint16_t>{12});

    // Stock scripts must be able to distinguish live sessions from replay
    // playback; the native is backed by an injectable provider for tests.
    ScriptEngine script;
    assert(script.init());
    const auto& stringNatives = script.ts()->getNatives();
    assert(stringNatives.at("strlwr")({VMValue("MiXeD")}).toString() == "mixed");
    assert(stringNatives.at("strupr")({VMValue("MiXeD")}).toString() == "MIXED");
    assert(stringNatives.at("trim")({VMValue(" \t value\n")}).toString() == "value");
    assert(stringNatives.at("strreplace")({VMValue("a-b-b"), VMValue("b"), VMValue("x")}).toString() == "a-x-x");
    assert(stringNatives.at("getwordcount")({VMValue(" one\t two  three ")}).toInt() == 3);
    assert(stringNatives.at("getwords")({VMValue("one two three"), VMValue(1), VMValue(2)}).toString() == "two three");
    assert(stringNatives.at("getfieldcount")({VMValue("one\ttwo\t")}).toInt() == 3);
    assert(stringNatives.at("getfields")({VMValue("one\ttwo\tthree"), VMValue(1)}).toString() == "two\tthree");
    // Existing input maps can call the jet action "jet", while OptionsDlg's
    // remap table calls the same action "mouseJet". Keep remap lookup and
    // row display aliases consistent so Jump can take a Space binding.
    assert(stringNatives.at("bind")({VMValue("moveMap"), VMValue("keyboard"),
                                      VMValue("space"), VMValue("jet")}).toInt() != 0);
    assert(stringNatives.at("actionmap::getcommand")({VMValue("moveMap"),
        VMValue("keyboard"), VMValue("space")}).toString() == "mouseJet");
    assert(stringNatives.at("actionmap::getbinding")({VMValue("moveMap"),
        VMValue("mouseJet")}).toString() == "keyboard\tspace");
    assert(stringNatives.at("unbind")({VMValue("moveMap"), VMValue("keyboard"),
                                        VMValue("space")}).toInt() != 0);
    assert(stringNatives.at("format")({VMValue("%1/%2"), VMValue("base"), VMValue("file.cs")}).toString() == "base/file.cs");
    assert(stringNatives.at("filename")({VMValue("scripts/server.cs")}).toString() == "server.cs");
    assert(stringNatives.at("filepath")({VMValue("scripts/server.cs")}).toString() == "scripts/");
    assert(stringNatives.at("filebase")({VMValue("scripts/server.cs")}).toString() == "server");
    assert(stringNatives.at("fileext")({VMValue("scripts/server.cs")}).toString() == ".cs");
    assert(stringNatives.at("getsubstr")({VMValue("abcdef"), VMValue(2), VMValue(-1)}).toString() == "cdef");
    script.ts()->execute(
        "function Lifecycle::onAdd(%this) { $lifecycleAdd = $lifecycleAdd + 1; }"
        "function Lifecycle::onFieldModified(%this,%field,%old,%new) { $lifecycleField = $lifecycleField + 1; }"
         "function Lifecycle::onRemove(%this) { $lifecycleRemove = $lifecycleRemove + 1; }"
         "function Listener::onDeleteNotify(%this,%deleted) { $lifecycleNotify = $lifecycleNotify + 1; }"
         "function Lifecycle::getName(%this) { return \"class:\" @ %this; }"
        "function Lifecycle::onTimer(%this,%value) { $timerTrace = $timerTrace @ %this @ \":\" @ %value; }"
        "function globalTimer(%value) { $timerTrace = $timerTrace @ \"global:\" @ %value; }"
        "function clientCmdPing(%a,%b) { $commandTrace = %a @ \":\" @ %b; }"
        "function serverCmdPing(%value) { $serverTrace = %value; }"
        "function onMissionEnd() { $missionTrace = $missionTrace @ \"end>\"; }"
        "function onMissionStart(%mission) { $missionTrace = $missionTrace @ \"start:\" @ %mission; }");
    assert(script.ts()->dispatchClientCommand({"Ping", "left", "right"}));
    assert(script.ts()->dispatchServerCommand({"Ping", "server"}));
    assert(script.ts()->getGlobal("$commandTrace").toString() == "left:right");
    assert(script.ts()->getGlobal("$serverTrace").toString() == "server");
    assert(!script.ts()->dispatchMissionCallback("onMissionEnded", {}));
    assert(script.ts()->dispatchMissionCallback("onMissionEnd", {}));
    assert(script.ts()->dispatchMissionCallback("onMissionStart", {VMValue("missions/test.mis")}));
    assert(script.ts()->getGlobal("$missionTrace").toString() == "end>start:missions/test.mis");
    script.ts()->registerNative("clientCmdNativePing", [](const auto& args) {
        return VMValue(args.empty() ? "" : args[0].toString());
    });
    assert(script.ts()->dispatchClientCommand({"NATIVEPING", "native"}));
    assert(script.ts()->callFunction("clientCmdNativePing", {VMValue("native")}).toString() == "native");
    const VMValue echoResult = script.ts()->getNatives().at("echo")({VMValue("one"), VMValue("two")});
    const VMValue warnResult = script.ts()->getNatives().at("warn")({VMValue("warning")});
    const VMValue errorResult = script.ts()->getNatives().at("error")({VMValue("failure")});
    assert(echoResult.type == VMValue::None && warnResult.type == VMValue::None &&
           errorResult.type == VMValue::None);
    const auto& log = Console::instance().getLog();
        assert(log.size() >= 3 && log[log.size() - 3] == "[INFO] one two" &&
               log[log.size() - 2] == "[WARN] TS:<runtime>:1: warning" &&
               log.back() == "[ERROR] TS:<runtime>:1: failure");
    script.ts()->execute("new SimGroup(LifecycleGroup) { new Lifecycle(LifecycleChild); };"
                         "new Listener(LifecycleListener);");
    assert(script.ts()->getGlobal("$lifecycleAdd").toInt() == 1);
    auto* lifecycleChild = script.findObject("LifecycleChild");
    auto* lifecycleListener = script.findObject("LifecycleListener");
    assert(lifecycleChild && lifecycleListener);
    script.ts()->execute("new SimGroup(CaseObject);");
    assert(script.deleteScriptObject("caseobject"));
    assert(!script.findObject("CaseObject"));
    assert(script.ts()->execute("LifecycleChild.getName();").toString() == "class:LifecycleChild");
    assert(script.addDeleteNotify(lifecycleListener, lifecycleChild));
    assert(script.setObjectField(lifecycleChild, "state", VMValue("ready")));
    assert(script.ts()->getGlobal("$lifecycleField").toInt() == 1);
    script.ts()->execute("LifecycleChild.StAtE = 1; LifecycleChild.state++; "
                         "$SemanticValue = LifecycleChild.STATE; "
                         "$SemanticArray[0] = 7; "
                         "function SemanticReturn(%value) { return %value; }");
    assert(script.ts()->getGlobal("$semanticvalue").toInt() == 2);
    assert(script.ts()->execute("$SemanticArray[0];").toInt() == 7);
    assert(script.ts()->execute("SemanticReturn(9);").toInt() == 9);
    assert(script.ts()->execute("LifecycleChild.missingField;").toString().empty());
    assert(VMValue("FALSE").toBool() == false);
    script.ts()->execute(
        "function ArgumentSemantics(%first,%second,%third) { "
        "$argumentTrace = %first @ \":\" @ %second @ \":\" @ %third; "
        "$argumentCount = %argc; $argumentZero = %argv[0]; $argumentTwo = %argv[2]; "
        "}"
        "$Indexed[2] = 4; $indexedAlias = $indexed2; "
        "ArgumentSemantics(\"one\");");
    assert(script.ts()->getGlobal("$argumentTrace").toString() == "one::");
    assert(script.ts()->getGlobal("$argumentCount").toInt() == 1);
    assert(script.ts()->getGlobal("$argumentZero").toString() == "one");
    assert(script.ts()->getGlobal("$argumentTwo").toString().empty());
    assert(script.ts()->getGlobal("$indexedAlias").toInt() == 4);
    script.ts()->execute(
        "function CallSemantics(%first,%second) { "
        "$callTrace = %argc @ \":\" @ %argv[0] @ \":\" @ %argv[1] @ \":\" @ %second; "
        "return %argc + 0; } "
        "function NestedCall(%value) { if (%value <= 0) return %argc; "
        "return NestedCall(%value - 1) + 1; } "
        "$callResult = CallSemantics(\"x\"); $nestedResult = NestedCall(3);");
    assert(script.ts()->getGlobal("$callTrace").toString() == "1:x::");
    assert(script.ts()->getGlobal("$callResult").toInt() == 1);
    assert(script.ts()->getGlobal("$nestedResult").toInt() == 4);
    script.ts()->execute(
        "function PackageProbe() { return \"base\"; }"
        "package PatchProbe { function PackageProbe() { return Parent::PackageProbe() @ \"-patch\"; } }"
        "activatePackage(\"PatchProbe\");"
        "$packageActive = PackageProbe();");
    assert(script.ts()->getGlobal("$packageActive").toString() == "base-patch");
    assert(script.ts()->isActivePackage("PatchProbe"));
    assert(script.ts()->execute("deactivatePackage(\"PatchProbe\"); PackageProbe();").toString() == "base");
    assert(!script.ts()->isActivePackage("PatchProbe"));
    script.ts()->execute(
        "function StackProbe() { return \"base\"; }"
        "package StackLow { function StackProbe() { return Parent::StackProbe() @ \"-low\"; } }"
        "package StackHigh { function StackProbe() { return Parent::StackProbe() @ \"-high\"; } }"
        "activatePackage(\"stacklow\"); activatePackage(\"STACKHIGH\");"
        "$stackResult = StackProbe();");
    assert(script.ts()->getGlobal("$stackResult").toString() == "base-low-high");
    assert(script.ts()->execute("deactivatePackage(\"stackhigh\"); StackProbe();").toString() == "base-low");
    assert(script.ts()->execute("deactivatePackage(\"STACKLOW\"); StackProbe();").toString() == "base");
    assert(script.ts()->execute("activatePackage(\"missingPackage\");").toInt() == 0);
    script.ts()->execute(
        "function NamespaceProbe::value() { return \"base\"; }"
        "package NamespacePatch { function NamespaceProbe::value() { return \"patch\"; } }"
        "activatePackage(\"namespacepatch\"); $namespaceResult = NamespaceProbe::value();");
    assert(script.ts()->getGlobal("$namespaceResult").toString() == "patch");
    assert(script.ts()->execute("deactivatePackage(\"NamespacePatch\"); NamespaceProbe::value();").toString() == "base");
    script.ts()->execute("package StaleParent { function StaleProbe() { return Parent::Missing(); } } activatePackage(\"StaleParent\"); StaleProbe();");
    assert(script.ts()->execute("function AfterParent() { return \"normal\"; } AfterParent();").toString() == "normal");
    script.ts()->clearPackages();
    assert(!script.ts()->isActivePackage("StaleParent"));
    script.ts()->execute("$syntaxBefore = 1; function Broken( { $syntaxAfter = 1; }");
    assert(script.ts()->getGlobal("$syntaxBefore").toInt() == 1);
    assert(script.ts()->getGlobal("$syntaxAfter").toInt() == 0);
    assert(script.ts()->execute("$postSyntax = 7;").type != VMValue::None);
    assert(script.ts()->getGlobal("$postSyntax").toInt() == 7);
    script.ts()->execute(
        "$short = 0; 0 && ($short = 1); 1 || ($short = 2); "
        "$assignLeft = 10; $assignRight = 3; $assignLeft = $assignRight; "
        "$compound = 5; $compound += 3; $compound *= 2; $compound %= 5; "
        "$compound |= 8; $compound &= 11; $compound ^= 2; $compound <<= 1; $compound >>= 2; "
        "$doCount = 0; do { $doCount++; } while ($doCount < 3); "
        "$numericStringEqual = (\"02\" == 2); $stringEqual = (\"Foo\" $= \"fOO\"); "
        "switch (2) { case 1: $switchResult = 1; break; case 2: $switchResult = 2; break; default: $switchResult = 3; } "
        "function EmptyReturn() { return; } EmptyReturn();");
    assert(script.ts()->getGlobal("$short").toInt() == 0);
    assert(script.ts()->getGlobal("$assignLeft").toInt() == 3);
    assert(script.ts()->getGlobal("$compound").toInt() == 5);
    assert(script.ts()->getGlobal("$doCount").toInt() == 3);
    assert(script.ts()->getGlobal("$numericStringEqual").toInt() == 1);
    assert(script.ts()->getGlobal("$stringEqual").toInt() == 1);
    assert(script.ts()->getGlobal("$switchResult").toInt() == 2);
    assert(script.ts()->callFunction("EmptyReturn", {}).type == VMValue::None);
    script.ts()->execute(
        "$loopTrace = \"\"; $i = 0; while ($i < 1) { $i++; $loopTrace = \"body\"; break; $loopTrace = \"bad\"; } "
        "while (0) { $loopTrace = \"bad2\"; } "
        "for ($j = 0; $j < 3; $j++) { if ($j == 1) continue; $loopTrace = $loopTrace @ $j; } "
        "$conditionProbe = 0; $conditionBodies = 0; while (++$conditionProbe < 3) { $conditionBodies++; } "
        "$forProbe = 0; for ($k = 0; ++$forProbe < 3; $k++) { } "
        "function ScopeProbe(%value) { %local = %value; return %local; } "
        "function Factorial(%value) { if (%value <= 1) return 1; return %value * Factorial(%value - 1); } "
        "$scopeResult = ScopeProbe(7); $factorial = Factorial(5); $outsideLocal = %local;");
    assert(script.ts()->getGlobal("$loopTrace").toString() == "body02");
    assert(script.ts()->getGlobal("$conditionProbe").toInt() == 3);
    assert(script.ts()->getGlobal("$conditionBodies").toInt() == 2);
    assert(script.ts()->getGlobal("$forProbe").toInt() == 3);
    assert(script.ts()->getGlobal("$scopeResult").toInt() == 7);
    assert(script.ts()->getGlobal("$factorial").toInt() == 120);
    assert(script.ts()->getGlobal("$outsideLocal").toInt() == 0);
    script.ts()->registerNative("Interop::Capture", [](const auto& args) {
        return VMValue(args.size() == 2 ? args[0].toString() + "|" + args[1].toString() : "");
    });
    assert(script.ts()->execute("interop::capture(\"left\", \"right\");").toString() == "left|right");
    assert(script.ts()->execute("LifecycleChild.deleteNotify(LifecycleListener);").toInt() == 1);
    assert(script.ts()->execute("LifecycleChild.clearNotify(LifecycleListener);").toInt() == 1);
    assert(script.ts()->execute("LifecycleChild.deleteNotify(LifecycleListener);").toInt() == 1);
    script.ts()->execute("new SimGroup(NotifyTarget); new Listener(NotifyListener); "
                         "NotifyTarget.deleteNotify(NotifyListener);");
    assert(script.deleteScriptObject("NotifyListener"));
    script.ts()->execute("new Listener(NotifyListener); $lifecycleNotify = 0;");
    assert(script.deleteScriptObject("NotifyTarget"));
    assert(script.ts()->getGlobal("$lifecycleNotify").toInt() == 0);
    const int lifecycleEvent = script.ts()->scheduleEvent(0.0, 100.0, "LifecycleChild", "noop", {});
    assert(script.ts()->isEventPending(lifecycleEvent));
    assert(script.deleteScriptObject("LifecycleGroup"));
    assert(script.ts()->getGlobal("$lifecycleRemove").toInt() == 1);
    assert(script.ts()->getGlobal("$lifecycleNotify").toInt() == 1);
    assert(!script.ts()->isEventPending(lifecycleEvent));
    assert(!script.findObject("LifecycleChild") && !script.findObject("LifecycleGroup"));

    script.ts()->execute("new Lifecycle(LifecycleTimer);");
    const int methodEvent = script.ts()->scheduleEvent(10.0, 1.0, "LifecycleTimer", "onTimer", {VMValue("method")}, true);
    const int globalEvent = script.ts()->scheduleEvent(10.0, 1.0, "0", "globalTimer", {VMValue("global")});
    const int invalidEvent = script.ts()->scheduleEvent(10.0, 1.0, "MissingObject", "globalTimer", {VMValue("invalid")});
    assert(script.ts()->getNatives().count("cancelevent") == 1);
    assert(script.ts()->processScheduledEvents(10.5) == 0);
    assert(script.ts()->getNatives().at("cancelevent")({VMValue(invalidEvent)}).toInt() == 1);
    assert(script.ts()->processScheduledEvents(11.0) == 2);
    // SimConsoleEvent: %this is the object's id.
    assert(script.ts()->getGlobal("$timerTrace").toString() ==
           std::to_string(script.findObject("LifecycleTimer")->id) + ":methodglobal:global");
    assert(!script.ts()->isEventPending(methodEvent) && !script.ts()->isEventPending(globalEvent));

    script.ts()->execute("new Lifecycle(ArrayFields) { Values[0] = 4; };"
                         "ArrayFields.values[0] += 3; "
                         "ArrayFields.VALUES[1] += 2; "
                         "ArrayFields.values[0]++; "
                         "ArrayFields.values[7] += 5; "
                         "$arrayFieldRead = ArrayFields.VALUES[0]; "
                         "$arrayFieldMissing = ArrayFields.values[9]; "
                         "$arrayFieldUndefinedCompound = ArrayFields.VALUES[7];");
    auto* arrayFields = script.findObject("ArrayFields");
    assert(arrayFields);
    assert(arrayFields->fields.at("Values[0]").toInt() == 8);
    assert(arrayFields->fields.at("VALUES[1]").toInt() == 2);
    assert(script.ts()->getGlobal("$arrayFieldRead").toInt() == 8);
    assert(script.ts()->getGlobal("$arrayFieldMissing").toString().empty());
    assert(script.ts()->getGlobal("$arrayFieldUndefinedCompound").toInt() == 5);

    script.setMissionObjects({
        ScriptMissionObject{0, "MissionTimer", "MissionTimerObject", "", {}}
    });
    script.ts()->execute("function MissionTimer::onTick(%this,%value) { $missionTimer = %this @ \":\" @ %value; }");
    const std::string timerId = std::to_string(script.missionObjects().front().id);
    const int missionEvent = script.ts()->scheduleEvent(20.0, 0.0, timerId, "onTick", {VMValue("tick")}, true);
    assert(script.ts()->processScheduledEvents(20.0) == 1);
    assert(script.ts()->getGlobal("$missionTimer").toString() == timerId + ":tick");
    assert(!script.ts()->isEventPending(missionEvent));
    const int globalMissionEvent = script.ts()->scheduleEvent(
        30.0, 0.0, "0", "globalTimer", {VMValue("survives")});
    script.cancelMissionEvents();
    assert(script.ts()->isEventPending(globalMissionEvent));
    assert(script.ts()->processScheduledEvents(30.0) == 1);
    assert(script.ts()->getGlobal("$timerTrace").toString().find("global:survives") != std::string::npos);
    script.clearMissionObjects();
    script.setMissionObjects({
        ScriptMissionObject{0, "SimGroup", "CycleA", "CycleB", {}},
        ScriptMissionObject{0, "SimGroup", "CycleB", "CycleA", {}}
    });
    const auto cycleOrder = script.missionDeletionOrder("CycleA");
    assert((cycleOrder == std::vector<std::string>{"CycleB", "CycleA"}));
    script.clearMissionObjects();
    script.ts()->execute("function MissionThing::onRemove(%this) { $missionRemovalTrace = $missionRemovalTrace @ %this @ \";\"; }");
    script.setMissionObjects({
        ScriptMissionObject{0, "MissionThing", "MissionRoot", "", {}},
        ScriptMissionObject{0, "MissionThing", "MissionChild", "MissionRoot", {}}
    });
    script.dispatchMissionObjectRemovalCallbacks();
    assert(script.ts()->getGlobal("$missionRemovalTrace").toString() == "MissionChild;MissionRoot;");
    script.clearMissionObjects();

    std::vector<std::string> damageCallbacks;
    script.ts()->registerNative("Player::onDamage", [&](const auto& args) {
        damageCallbacks.push_back("damage:" + args[0].toString());
        return VMValue(1);
    });
    script.ts()->registerNative("Player::onRepair", [&](const auto& args) {
        damageCallbacks.push_back("repair:" + args[0].toString());
        return VMValue(1);
    });
    script.setDemoStateProvider([] { return false; });
    script.setDemoModeProvider([] { return false; });
    const auto& natives = script.ts()->getNatives();
    assert(natives.at("strcmp")({VMValue("a"), VMValue("z")}).toInt() == -1);
    assert(natives.at("strcmp")({VMValue("z"), VMValue("a")}).toInt() == 1);
    assert(natives.at("strcmp")({VMValue("same"), VMValue("same")}).toInt() == 0);
    assert(natives.at("isdemo")({}).toInt() == 0);
    assert(natives.at("isdemoplaying")({}).toInt() == 0);
    script.setDemoStateProvider([] { return true; });
    assert(script.isDemoPlaying());
    assert(natives.at("isdemoplaying")({}).toInt() == 1);
    assert(natives.at("isdemo")({}).toInt() == 0);
    script.setDemoModeProvider([] { return true; });
    assert(natives.at("isdemo")({}).toInt() == 1);
    script.setDemoStateProvider([] { return false; });
    assert(!script.isDemoPlaying());
    assert(natives.at("isdemoplaying")({}).toInt() == 0);
    assert(natives.at("isdemo")({}).toInt() == 1);

    script.setControlObjectProvider([] { return 17; });
    script.setCameraObjectProvider([] { return 23; });
    assert(natives.at("getcontrolobject")({}).toInt() == 17);
    assert(natives.at("getcontrolobjectid")({}).toInt() == 17);
    assert(natives.at("serverconnection::getcontrolobject")({}).toInt() == 17);
    assert(natives.at("getcameraobject")({}).toInt() == 23);
    assert(natives.at("gameconnection::getcameraobject")({}).toInt() == 23);
    script.setControlObjectProvider([] { return -1; });
    script.setCameraObjectProvider([] { return -1; });
    assert(natives.at("getcontrolobject")({}).toInt() == -1);
    assert(natives.at("getcameraobject")({}).toInt() == -1);
    script.setServerStateProvider([] { return false; });
    script.setClientStateProvider([] { return true; });
    assert(natives.at("isserver")({}).toInt() == 0);
    assert(natives.at("isclient")({}).toInt() == 1);
    script.setServerStateProvider([] { return true; });
    script.setClientStateProvider([] { return false; });
    assert(natives.at("isserver")({}).toInt() == 1);
    assert(natives.at("isclient")({}).toInt() == 0);
    script.setConnectionStateProvider([] {
        ScriptConnectionState state;
        state.serverAddress = "192.0.2.10:28000";
        state.serverPort = 28000;
        state.clientName = "LoopbackObserver";
        state.clientId = 7;
        state.missionName = "Dustbowl";
        state.missionType = "Capture the Flag";
        state.missionCrc = 0x78563412u;
        state.online = true;
        state.observer = true;
        return state;
    });
    assert(natives.at("getserveraddress")({}).toString() == "192.0.2.10:28000");
    assert(natives.at("getserverport")({}).toInt() == 28000);
    assert(natives.at("getclientname")({}).toString() == "LoopbackObserver");
    assert(natives.at("getclientid")({}).toInt() == 7);
    assert(natives.at("getmissionname")({}).toString() == "Dustbowl");
    assert(natives.at("getmissiontype")({}).toString() == "Capture the Flag");
    assert((uint32_t)natives.at("getmissioncrc")({}).toInt() == 0x78563412u);
    assert(natives.at("isonline")({}).toInt() == 1);
    assert(natives.at("isobserver")({}).toInt() == 1);

    script.setObjectStateProvider([](int id, ScriptObjectState& state) {
        if (id != 42) return false;
        state.datablockId = 77;
        state.className = "Player";
        state.shapeName = "shapes/test.dts";
        state.skinName = "blue";
        state.profileName = "TestProfile";
        state.type = 0x1234;
        state.name = "TestPlayer";
         state.position = {1.25f, 2.5f, -3.75f};
         state.rotation = {0.0f, 0.7071f, 0.0f};
         state.rotationW = 0.7071f;
         state.hasRotation = true;
         state.sensorGroup = 4;
         state.headPitch = 0.25f;
         state.headYaw = -0.5f;
         state.hasHeadAngles = true;
         state.barrelPitch = 0.75f;
         state.barrelYaw = -0.25f;
         state.hasTurretAim = true;
         state.shieldLevel = 0.6f;
         state.hasShield = true;
         state.health = 80.0f;
         state.maxHealth = 100.0f;
         state.damageState = 2;
         state.hasDamageState = true;
         state.jetting = true;
         state.frozen = false;
         state.braking = true;
         state.hasVehicleState = true;
         state.cloaked = true;
         state.hasCloak = true;
         state.hasHealth = true;
        state.hasMaxHealth = true;
        state.teamId = 2;
        state.state = 1;
        return true;
    });
    assert(natives.at("isobject")({VMValue("42")}).toInt() == 1);
    assert(natives.at("getdatablock")({VMValue(42)}).toInt() == 77);
    assert(natives.at("getclassname")({VMValue(42)}).toString() == "Player");
    assert(natives.at("getshapefile")({VMValue(42)}).toString() == "shapes/test.dts");
    assert(natives.at("getshapename")({VMValue(42)}).toString() == "shapes/test.dts");
    assert(natives.at("getskinname")({VMValue(42)}).toString() == "blue");
    assert(natives.at("getprofilename")({VMValue(42)}).toString() == "TestProfile");
    assert(natives.at("gettype")({VMValue(42)}).toInt() == 0x1234);
    assert(natives.at("getname")({VMValue(42)}).toString() == "TestPlayer");
    assert(natives.at("getposition")({VMValue(42)}).toString() == "1.25 2.5 -3.75");
    assert(natives.at("getrotation")({VMValue(42)}).toString() == "0 0.7071 0 0.7071");
    assert(natives.at("getsensorgroup")({VMValue(42)}).toInt() == 4);
    assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("rotation")}).toString() == "0 0.7071 0 0.7071");
    assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("headRotation")}).toString() == "0.25 -0.5");
    assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("barrelRotation")}).toString() == "0.75 -0.25");
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("shieldLevel")}).toFloat() == 0.6f);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("damageState")}).toInt() == 2);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("jetting")}).toInt() == 1);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("braking")}).toInt() == 1);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("cloaked")}).toInt() == 1);
    assert(natives.at("getteam")({VMValue(42)}).toInt() == 2);
    assert(natives.at("getstate")({VMValue(42)}).toInt() == 1);
    assert(std::abs(natives.at("getdamagelevel")({VMValue(42)}).toFloat() - 0.2f) < 0.0001f);
    assert(natives.at("getrepairrate")({VMValue(42)}).toFloat() == 0.0f);
    assert(natives.at("isobject")({VMValue("999")}).toInt() == 0);
    assert(natives.at("getclassname")({VMValue(999)}).toString().empty());
    assert(natives.at("getshapename")({VMValue(999)}).toString().empty());
    assert(natives.at("getskinname")({VMValue(999)}).toString().empty());
    assert(natives.at("getprofilename")({VMValue(999)}).toString().empty());
    assert(natives.at("ismemberofclass")({VMValue(42), VMValue("Player")}).toInt() == 1);
    assert(natives.at("ismemberofclass")({VMValue(42), VMValue("GameBase")}).toInt() == 1);
    assert(natives.at("ismemberofclass")({VMValue(999), VMValue("Player")}).toInt() == 0);
    assert(natives.at("istypeof")({VMValue(42), VMValue("Player")}).toInt() == 1);
    assert(natives.at("istypeof")({VMValue(42), VMValue(0x1234)}).toInt() == 1);
    assert(natives.at("getposition")({VMValue(999)}).toString() == "0 0 0");

    auto* testData = new ScriptObject;
    testData->className = "PlayerData";
    testData->name = "TestPlayerData";
    testData->fields["mass"] = VMValue(42.5f);
    testData->fields["shapeFile"] = VMValue("shapes/test.dts");
    script.addObject(testData);
    auto* testObject = new ScriptObject;
    testObject->className = "Player";
    testObject->name = "TestScriptObject";
    testObject->fields["datablock"] = VMValue("TestPlayerData");
    testObject->fields["dynamicValue"] = VMValue("initial");
    testObject->internals["parent"] = VMValue("MissionGroup");
    script.addObject(testObject);
    auto* missionGroup = new ScriptObject;
    missionGroup->className = "SimGroup";
    missionGroup->name = "MissionGroup";
    script.addObject(missionGroup);
    assert(natives.at("getfieldvalue")({VMValue("TestScriptObject"), VMValue("dynamicValue")}).toString() == "initial");
    assert(natives.at("getfieldvalue")({VMValue("TestScriptObject"), VMValue("DYNAMICVALUE")}).toString() == "initial");
    assert(natives.at("getdatafield")({VMValue("TestScriptObject"), VMValue("mass")}).toFloat() == 42.5f);
    assert(natives.at("setfieldvalue")({VMValue("TestScriptObject"), VMValue("dynamicValue"), VMValue("changed")}).toInt() == 1);
    assert(testObject->fields["dynamicValue"].toString() == "changed");
    assert(natives.at("getgroup")({VMValue("TestScriptObject")}).toString() == "MissionGroup");
    assert(natives.at("getcount")({VMValue("MissionGroup")}).toInt() == 1);
    assert(natives.at("getname")({VMValue("TestScriptObject")}).toString() == "TestScriptObject");
    assert(natives.at("getfield")({VMValue("a\tb"), VMValue(1)}).toString() == "b");
    assert(natives.at("setfield")({VMValue("a\tb"), VMValue(0), VMValue("x")}).toString() == "x\tb");
    assert(natives.at("getfield")({VMValue("999"), VMValue("field")}).toString() == "999");
    // getField is a string function even when the text is an object's id
    // (inventoryHud.cs: getField(%client.grenadeIndex, %x) with index "5").
    assert(natives.at("getfield")({VMValue(std::to_string(testObject->id)), VMValue(0)}).toString() ==
           std::to_string(testObject->id));
    assert(natives.at("getdatafield")({VMValue("42"), VMValue("mass")}).toString().empty());

    script.setMissionObjects({
        ScriptMissionObject{0, "SimGroup", "MissionGroup", "", {}},
        ScriptMissionObject{0, "SimGroup", "TeamGroup", "MissionGroup", {}},
        ScriptMissionObject{0, "StaticShape", "FirstShape", "TeamGroup", {{"shapeFile", VMValue("first.dts")}}},
        ScriptMissionObject{0, "StaticShape", "SecondShape", "TeamGroup", {}}
    });
    // Mission objects take consecutive dynamic SimObject ids.
    const int missionGroupId = script.missionObjects()[0].id;
    const int teamGroupId = script.missionObjects()[1].id;
    const int firstShapeId = script.missionObjects()[2].id;
    const int secondShapeId = script.missionObjects()[3].id;
    assert(missionGroupId >= 1027 && teamGroupId == missionGroupId + 1);
    assert(natives.at("isobject")({VMValue(missionGroupId)}).toInt() == 1);
    assert(natives.at("getname")({VMValue(firstShapeId)}).toString() == "FirstShape");
    assert(natives.at("getid")({VMValue("TeamGroup")}).toInt() == teamGroupId);
    assert(natives.at("getgroup")({VMValue(firstShapeId)}).toInt() == teamGroupId);
    assert(natives.at("getcount")({VMValue(teamGroupId)}).toInt() == 2);
    assert(natives.at("getobject")({VMValue(teamGroupId), VMValue(0)}).toInt() == firstShapeId);
    assert(natives.at("nextobject")({VMValue(firstShapeId)}).toInt() == secondShapeId);
    assert(natives.at("prevobject")({VMValue(secondShapeId)}).toInt() == firstShapeId);
    assert(natives.at("getfieldvalue")({VMValue(firstShapeId), VMValue("SHAPEFILE")}).toString() == "first.dts");
    assert(natives.at("delete")({VMValue(teamGroupId)}).toInt() == 1);
    assert(!natives.at("isobject")({VMValue(teamGroupId)}).toInt());
    assert(!natives.at("isobject")({VMValue(firstShapeId)}).toInt());
    assert(natives.at("isobject")({VMValue(missionGroupId)}).toInt() == 1);
    script.clearMissionObjects();

    int changedTeam = -1;
    script.setTeamMutationProvider([&](int objectId, int team) {
        changedTeam = objectId == 42 ? team : -1;
        return objectId == 42 && team >= 0;
    });
    assert(natives.at("setteam")({VMValue(42), VMValue(1)}).toInt() == 1);
    assert(changedTeam == 1);
    assert(natives.at("setteam")({VMValue(99), VMValue(1)}).toInt() == 0);
    assert(natives.at("setmountedimage")({VMValue(42), VMValue(0), VMValue(7)}).toInt() == 0);

    ScriptLoadoutState loadout;
    loadout.hasInventory = true;
    loadout.inventory["DiscPack"] = 3;
    loadout.maxInventory["DiscPack"] = 5;
    loadout.hasWeapons = true;
    loadout.weaponCount = 4;
    loadout.currentWeapon = 2;
    loadout.weaponAmmo[2] = 17;
    loadout.ammo = 17;
    loadout.hasBackpack = true;
    loadout.backpackIndex = 6;
    loadout.backpackActive = true;
    script.setLoadoutStateProvider([loadout] { return loadout; });
    assert(natives.at("getinventory")({VMValue("Player"), VMValue("DiscPack")}).toInt() == 3);
    assert(natives.at("maxinventory")({VMValue("Player"), VMValue("DiscPack")}).toInt() == 5);
    assert(natives.at("getweaponammo")({VMValue(2)}).toInt() == 17);
    assert(natives.at("getweaponammo")({VMValue(1)}).toInt() == -1);
    assert(natives.at("getammo")({}).toInt() == 17);
    assert(natives.at("getcurrentweapon")({}).toInt() == 2);
    assert(natives.at("getweaponcount")({}).toInt() == 4);
    assert(natives.at("getbackpack")({}).toInt() == 6);
    script.setLoadoutStateProvider([] { return ScriptLoadoutState{}; });
    assert(natives.at("getammo")({}).toInt() == -1);
    assert(natives.at("getcurrentweapon")({}).toInt() == -1);
    assert(natives.at("getweaponcount")({}).toInt() == 0);
    assert(natives.at("getbackpack")({}).toInt() == -1);

    int changedObject = -1;
    float changedHealth = -1.0f;
    float changedEnergy = -1.0f;
    float changedRepairRate = -1.0f;
    int changedSlot = -1;
    int changedAmmo = -1;
    script.setHealthMutationProvider([&](int objectId, float value) {
        changedObject = objectId; changedHealth = value; return objectId == 42;
    });
    script.setEnergyMutationProvider([&](int objectId, float value) {
        changedObject = objectId; changedEnergy = value; return objectId == 42;
    });
    script.setRepairRateMutationProvider([&](int objectId, float value) {
        changedObject = objectId; changedRepairRate = value; return objectId == 42;
    });
    script.setWeaponAmmoMutationProvider([&](int objectId, int slot, int ammo) {
        changedObject = objectId; changedSlot = slot; changedAmmo = ammo; return objectId == 42;
    });
    script.setCurrentWeaponMutationProvider([&](int objectId, int slot) {
        changedObject = objectId; changedSlot = slot; return objectId == 42;
    });
    assert(natives.at("sethealth")({VMValue(42), VMValue(125.0f)}).toInt() == 1);
    assert(changedObject == 42 && changedHealth == 100.0f);
    assert(natives.at("setenergylevel")({VMValue(42), VMValue(-5.0f)}).toInt() == 1);
    assert(changedEnergy == 0.0f);
    assert(natives.at("setrepairrate")({VMValue(42), VMValue(5.0f)}).toInt() == 1);
    assert(changedRepairRate == 5.0f);
    assert(natives.at("setweaponammo")({VMValue(42), VMValue(2), VMValue(19)}).toInt() == 1);
    assert(changedSlot == 2 && changedAmmo == 19);
    assert(natives.at("setcurrentweapon")({VMValue(42), VMValue(2)}).toInt() == 1);
    assert(natives.at("sethealth")({VMValue(99), VMValue(50.0f)}).toInt() == 0);
    script.setVelocityMutationProvider([&](int id, const Point3F& value) {
        velocityId = id;
        velocity = value;
        return id == 42;
    });
    assert(natives.at("setfieldvalue")({VMValue("42"), VMValue("velocity"), VMValue("3 4 5")}).toInt() == 1);
    assert(velocityId == 42 && velocity.x == 3.0f && velocity.y == 4.0f && velocity.z == 5.0f);
    assert(natives.at("damage")({VMValue(42), VMValue(20.0f)}).toInt() == 1);
    assert(changedHealth == 60.0f);
    assert(natives.at("repair")({VMValue(42), VMValue(10.0f)}).toInt() == 1);
    assert(changedHealth == 90.0f);
    assert((damageCallbacks == std::vector<std::string>{"damage:42", "repair:42"}));
    assert(natives.at("setrepairrate")({VMValue("42"), VMValue(-1.0f)}).toInt() == 0);
    assert(natives.at("sethealth")({VMValue(42), VMValue("nan")}).toInt() == 0);
    assert(natives.at("setinventory")({VMValue("42"), VMValue("DiscPack"), VMValue(3)}).toInt() == 0);
    assert(natives.at("setweaponammo")({VMValue(42), VMValue(2), VMValue(-2)}).toInt() == 0);

    int inventoryObject = -1;
    std::string inventoryItem;
    int inventoryDelta = 0;
    script.setInventoryMutationProvider([&](int objectId, const std::string& item, int delta) {
        inventoryObject = objectId;
        inventoryItem = item;
        inventoryDelta = delta;
        return objectId == 42 && item == "DiscPack";
    });
    assert(natives.at("setinventory")({VMValue(42), VMValue("DiscPack"), VMValue(3)}).toInt() == 1);
    assert(inventoryObject == 42 && inventoryItem == "DiscPack" && inventoryDelta == 3);
    assert(natives.at("incinventory")({VMValue(42), VMValue("DiscPack"), VMValue(2)}).toInt() == 1);
    assert(inventoryDelta == 2);
    assert(natives.at("decinventory")({VMValue(42), VMValue("DiscPack"), VMValue(1)}).toInt() == 1);
    assert(inventoryDelta == -1);
    script.setInventoryMutationProvider({});
    assert(natives.at("setinventory")({VMValue(42), VMValue("DiscPack"), VMValue(3)}).toInt() == 0);

    Engine::instance().scr = nullptr;
    Engine::instance().filesys = nullptr;
    delete testFileSystem;
    {
        // Server GameConnection packets decode with the demo reader: the
        // remote command's tags arrive with their NetStringEvents first and
        // expand like RemoteCommandEvent::process.
        GameConnection connection;
        std::vector<std::vector<uint8_t>> packets;
        connection.deliver = [&](const std::vector<uint8_t>& packet) { packets.push_back(packet); };
        const std::string command = NetStrings::literal("ServerMessage");
        const std::string type = NetStrings::literal("MsgProbe");
        const std::string format = NetStrings::literal("%1 joined the %2.");
        connection.sendRemoteCommand({command, type, format, "Bob", "game", "12", "-40000"});
        connection.setMissionCRC(0x1234abcd);
        connection.checkPacketSend(1.0);
        assert(packets.size() == 1);
        DemoParser parser;
        PacketData pd = parser.parsePacket(packets[0].data(), packets[0].size(), -1);
        const NetEventInfo* remote = nullptr;
        bool crc = false;
        int strings = 0;
        for (const auto& event : pd.events) {
            if (event.classId == T2Demo::NetEventClassFirst + 9) remote = &event;
            if (event.classId == T2Demo::NetEventClassFirst + 13) crc = true;
            if (event.classId == T2Demo::NetEventClassFirst + 7) ++strings;
        }
        assert(strings == 3 && crc && remote);
        assert(remote->arguments.size() == 7);
        assert(remote->arguments[0] == "ServerMessage" && remote->arguments[1] == "MsgProbe");
        assert(remote->arguments[2] == "Bob joined the game.");
        assert(remote->arguments[5] == "12" && remote->arguments[6] == "-40000");
        // Nothing new to send: the next packet carries no events again.
        connection.checkPacketSend(2.0);
        assert(packets.size() == 2);
        PacketData again = parser.parsePacket(packets[1].data(), packets[1].size(), -1);
        assert(again.events.empty());
    }
    {
        // V12 ShapeBase::onCameraScopeQuery falls back to 1000m visible
        // distance when a mission has no Sky object.
        script.ts()->execute("new GameConnection(NoSkyScopeConnection);"
                             "new Camera(NoSkyScopeCamera);"
                             "new Camera(NoSkyScopeTarget) { position = \"0 500 0\"; };");
        auto* server = EngineObjects::get<GameConnection>("NoSkyScopeConnection");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packetIndex = 0;
        bool dropNext = false;
        server->deliver = [&](const std::vector<uint8_t>& packet) {
            if (dropNext) { dropNext = false; return; }
            client.receivePacket(packet.data(), packet.size());
        };
        client.onServerPacket = [&](const std::vector<uint8_t>& packet) {
            PacketData data = parser.parsePacket(packet.data(), packet.size(), packetIndex++);
            for (const auto& event : data.events)
                if (event.ghostMessage >= 0)
                    client.clientGhostMessage(event.ghostMessage, event.ghostSequence,
                                              (uint32_t)event.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& packet) {
            V12BitStream stream(packet.data(), packet.size());
            V12::DnetHeader header;
            assert(V12::readDnetHeader(stream, header));
            if (header.packetType == V12::PacketType::Data) parser.onSendPacketTrigger();
            server->receivePacket(packet.data(), packet.size());
        };
        server->activateGhosting();
        double now = 50.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        server->setControlObject("NoSkyScopeCamera");
        for (int i = 0; i < 8; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        const std::string farTarget = ScriptEngine::instance().objectKey(
            ScriptEngine::instance().findObject("NoSkyScopeTarget"));
        assert(server->ghostIndex(farTarget) >= 0);

        // Loading pauses normal client sends. Lose the first packet carrying
        // a new ghost and verify the server resends its creation before it
        // considers the object known, even across a full receive window.
        script.ts()->execute("new Camera(LoadingScopeTarget) { position = \"0 10 0\"; };");
        const auto loadingTarget = script.objectKey(script.findObject("LoadingScopeTarget"));
        const auto clientSeq = client.protocolState().lastSent();
        const auto serverSeq = server->protocolState().lastSent();
        dropNext = true;
        server->checkPacketSend(now);
        assert(!dropNext && server->ghostIndex(loadingTarget) < 0);
        for (int i = 1; i <= 40; ++i) server->checkPacketSend(now + i * 0.2);
        assert(client.protocolState().lastSent() == clientSeq);
        assert(server->protocolState().lastSent() == serverSeq + 41);
        const int recovered = server->ghostIndex(loadingTarget);
        assert(recovered >= 0 && parser.getParseFault().empty());
        const auto* target = parser.getGhostTracker().getGhost(recovered);
        assert(target && target->className == "Camera" && target->position.y == 10.0f);
    }
    {
        // activateGhosting sends the ScopeAlways scene as GhostAlwaysObject
        // events the demo reader turns into ghosts with their scene fields.
        script.ts()->execute(
            "new TerrainBlock(GhostTerrain) { terrainFile = \"Minotaur.ter\"; detailTexture = \"details/baddet1\"; "
            "  squareSize = \"8\"; emptySquares = \"150887 151143\"; position = \"-1024 -1024 0\"; };"
            "new Sky(GhostSky) { materialList = \"sky_badlands_cloudy.dml\"; fogColor = \"0.5 0.4 0.3 1\"; "
            "  visibleDistance = \"1200\"; fogDistance = \"600\"; fogVolume1 = \"300 0 200\"; "
            "  fogVolumeColor1 = \"0.1 0.2 0.3 1\"; cloudText1 = \"skies/cloud1\"; windVelocity = \"1 2 0\"; };"
            "new Sun(GhostSun) { direction = \"0.57735 0.57735 -0.57735\"; color = \"0.6 0.6 0.6 1\"; ambient = \"0.2 0.2 0.2 1\"; };"
            "new InteriorInstance(GhostInterior) { interiorFile = \"xbunk1.dif\"; position = \"10 20 30\"; "
            "  rotation = \"0 0 1 90\"; scale = \"1 1 1\"; showTerrainInside = \"0\"; };"
            "new TSStatic(GhostStatic) { shapeName = \"xorg20.dts\"; position = \"1 2 3\"; };"
            "new MissionArea(GhostArea) { area = \"-536 -648 880 592\"; flightCeiling = \"300\"; flightCeilingRange = \"20\"; };"
            "new WaterBlock(GhostWater) { position = \"0 0 50\"; scale = \"128 128 20\"; liquidType = \"Lava\"; "
            "  surfaceTexture = \"liquidTiles/lava\"; density = \"2\"; };");
        const Point3F priorWind= getTorchWindVelocity();
        Sky skyStateProbe;
        skyStateProbe.setCloudStorm(false,2.0f,1.0);
        assert(skyStateProbe.cloudOpacity(1.0)==1.0f&&skyStateProbe.cloudOpacity(2.0)==0.5f&&
               skyStateProbe.cloudOpacity(3.0)==0.0f);
        skyStateProbe.setStormFog(0.25f,1.0f,1.0);
        assert(skyStateProbe.stormFogOpacity(1.0)==1.0f&&
               std::fabs(skyStateProbe.stormFogOpacity(1.5)-0.625f)<1e-6f&&
               skyStateProbe.stormFogOpacity(2.0)==0.25f);
        auto* ghostSky=ScriptEngine::instance().findObject("GhostSky");
        assert(ghostSky);
        EngineObjects::attach(ghostSky);
        auto* skyNet=dynamic_cast<NetObject*>(ghostSky->engine.get());
        assert(skyNet);
        script.ts()->execute("GhostSky.setWindVelocity(5, 6, 7);");
        const Point3F skyWind=torchWindVelocityToTorque();
        assert(skyWind.x==5.0f&&skyWind.y==6.0f&&skyWind.z==7.0f);
        const auto& skyNatives=script.ts()->getNatives();
        skyNatives.at("sky::stormclouds")({VMValue("GhostSky"),VMValue(0),VMValue(2)});
        skyNatives.at("sky::stormcloudsshow")({VMValue("GhostSky"),VMValue(0)});
        skyNatives.at("sky::stormfog")({VMValue("GhostSky"),VMValue(0.25f),VMValue(1)});
        skyNatives.at("sky::stormfogshow")({VMValue("GhostSky"),VMValue(0)});
        assert((skyNet->pendingMask&(1u<<2))&&(skyNet->pendingMask&(1u<<3))&&
               (skyNet->pendingMask&(1u<<6))&&(skyNet->pendingMask&(1u<<7)));
        setTorchWindVelocity(priorWind);
        GameConnection connection;
        std::vector<std::vector<uint8_t>> packets;
        connection.deliver = [&](const std::vector<uint8_t>& packet) { packets.push_back(packet); };
        connection.activateGhosting();
        // The events fill packets to the connection's packetSize (200
        // bytes by default), so the scene spans several packets.
        for (int i = 0; i < 12; ++i) connection.checkPacketSend(10.0 + i);
        assert(packets.size() == 12);
        DemoParser parser;
        for (const auto& packet : packets) parser.parsePacket(packet.data(), packet.size(), -1);
        for (const auto& packet : packets) assert(packet.size() <= V12::MaxPacketDataSize);
        assert(parser.getParseFault().empty());
        const GhostTracker& tracker = parser.getGhostTracker();
        std::map<std::string, const GhostEntry*> byClass;
        for (int index = 1024 - 7; index < 1024; ++index) {
            const GhostEntry* ghost = tracker.getGhost(index);
            assert(ghost);
            byClass[ghost->className] = ghost;
        }
        assert(byClass.size() == 7);
        auto prop = [&](const char* cls, const char* name) {
            const auto* ghost = byClass.at(cls);
            for (const auto& [key, value] : ghost->sceneProps) if (key == name) return value;
            return std::string();
        };
        assert(prop("TerrainBlock", "terrainFile") == "Minotaur.ter");
        assert(prop("TerrainBlock", "emptySquares") == "150887 151143");
        assert(prop("Sky", "materialList") == "sky_badlands_cloudy.dml");
        assert(prop("Sky", "cloudText1") == "skies/cloud1");
        assert(prop("Sky","stormCloudsOn")=="0");
        assert(prop("Sky","stormCloudState")=="2"&&prop("Sky","stormCloudTime")=="2");
        assert(prop("Sky","stormFogEndPercentage")=="0.25"&&prop("Sky","stormFogTime")=="1");
        assert(prop("InteriorInstance", "interiorFile") == "xbunk1.dif");
        assert(prop("TSStatic", "shapeName") == "xorg20.dts");
        assert(prop("MissionArea", "area") == "-536 -648 880 592");
        assert(prop("WaterBlock", "liquidType") == "4");
        assert(std::abs(byClass.at("InteriorInstance")->position.x - 10.0f) < 1e-4f);
        // The client answers GhostAlwaysDone with ReadyForNormalGhosts; the
        // ghost section then opens (empty: every object went as an event).
        V12::ProtocolState client;
        V12::DnetHeader header;
        for (const auto& packet : packets) {
            V12BitStream stream(packet.data(), packet.size());
            assert(V12::readDnetHeader(stream, header));
            client.processReceived(header);
        }
        V12::ClientPacketOptions reply;
        reply.events.push_back(V12::makeGhostingMessageEvent(1, GameConnection::ReadyForNormalGhosts, 0));
        const auto replyPacket = client.buildClientPacket(reply);
        connection.receivePacket(replyPacket.data(), replyPacket.size());
        assert(connection.isGhosting());
    }
    {
        // transmitDataBlocks over a local link: more datablocks than the
        // DataBlockQueueCount window; each SimDataBlockEvent decodes in the
        // demo reader, and the client role's acks bring dataBlocksDone.
        std::string source =
            "datablock AudioDescription(LinkDescription) { volume = 1.0; is3D = true; };"
            "datablock AudioProfile(LinkSound) { filename = \"fx/misc/thunder.wav\"; description = LinkDescription; };"
            "function GameConnection::dataBlocksDone(%this, %sequence) { $LinkDone = %sequence; }"
            "new GameConnection(LinkClient);";
        for (int i = 0; i < 20; ++i)
            source += "datablock DebrisData(LinkDebris" + std::to_string(i) + ") { numBounces = " +
                      std::to_string(i) + "; shapeName = \"debris_generic.dts\"; };";
        script.ts()->execute(source);
        auto* server = EngineObjects::get<GameConnection>("LinkClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            parser.parsePacket(p.data(), p.size(), packets++);
        };
        // The recording's SendPacket block: the reader follows the client's
        // own packet sequence.
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->transmitDataBlocks(7);
        for (int tick = 0; tick < 200 && script.ts()->getGlobal("$LinkDone").toString().empty(); ++tick) {
            server->checkPacketSend(100.0 + tick);
            client.checkPacketSend(100.0 + tick + 0.5);
        }
        assert(parser.getParseFault().empty());
        assert(script.ts()->getGlobal("$LinkDone").toString() == "7");
        ScriptObject* group = ScriptEngine::instance().findObject("DataBlockGroup");
        assert(group);
        const size_t total = (size_t)group->internals["__childCount"].toInt();
        const auto& blocks = parser.getInitialBlock().dataBlocks;
        assert(total >= 22 && blocks.size() == total);
        // Ids go out as id - DataBlockObjectIdFirst.
        ScriptObject* debris = ScriptEngine::instance().findObject("LinkDebris19");
        auto decoded = blocks.find((uint32_t)ScriptEngine::instance().objectId(debris) - 3);
        assert(decoded != blocks.end() && decoded->second.className == "DebrisData");
        assert(decoded->second.decoded.debris.numBounces == 19);
        assert(decoded->second.decoded.debris.shape == "debris_generic.dts");
        ScriptObject* sound = ScriptEngine::instance().findObject("LinkSound");
        auto profile = blocks.find((uint32_t)ScriptEngine::instance().objectId(sound) - 3);
        assert(profile != blocks.end() && profile->second.decoded.audioFilename == "fx/misc/thunder.wav");
        // The client's modified key is current: nothing more to send.
        script.ts()->execute("$LinkDone = \"\";");
        server->transmitDataBlocks(8);
        assert(script.ts()->getGlobal("$LinkDone").toString() == "8");
    }
    {
        // scan.l FLOAT is {INTEGER}.{INTEGER}: "<id>.field" is an object id
        // and a field access.
        script.ts()->execute("new ScriptObject(IdFieldProbe) { text = \"LOBBY\"; };");
        const int id = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("IdFieldProbe"));
        script.ts()->execute("$idFieldTest = (" + std::to_string(id) + ".text $= \"LOBBY\"); $floatTest = 3.25 + 1.5e1;");
        assert(script.ts()->getGlobal("$idFieldTest").toInt() == 1);
        assert(std::abs(script.ts()->getGlobal("$floatTest").toFloat() - 18.25f) < 1e-4f);
    }
    {
        // An exec'd file's top-level locals live in its own frame; eval runs
        // in the caller's frame.
        script.ts()->execute("for (%i = 0; %i < 3; %i++) eval(\"$frameProbe\" @ %i @ \" = %i + 10;\");", "frame_probe.cs");
        assert(script.ts()->getGlobal("$frameProbe2").toInt() == 12);
    }
    {
        // A client's Camera: scoped to it and made its control object, it is
        // ghosted, its packet data carries position and mode, and the
        // client's moves fly it (ProcessList: one tick per move).
            script.ts()->execute("new GameConnection(CamLinkClient);"
                                 "new Camera(CamLinkCamera) { position = \"10 20 30\"; };");
        auto* server = EngineObjects::get<GameConnection>("CamLinkClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        GameState lastCamera{};
        bool sawCamera = false;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
            if (pd.gameState.hasCameraTransform) { lastCamera = pd.gameState; sawCamera = true; }
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 300.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("CamLinkCamera.scopeToClient(CamLinkClient); CamLinkClient.setControlObject(CamLinkCamera);");
        assert(script.ts()->getGlobal("$dummy").toString().empty());
        ClientMoveIn forward;
        forward.y = 32; // full forward
        for (int tick = 0; tick < 10; ++tick) {
            client.pushMove(forward);
            client.checkPacketSend(now);
            SimState::advanceServer(now);
            server->checkPacketSend(now + 0.01);
            now += 0.032;
        }
        // The unchanged control state goes whole again after
        // ControlStateSkipAmount packets of position only.
        for (int i = 0; i < GameConnection::ControlStateSkipAmount + 4; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        const int ghostIndex = server->ghostIndex(ScriptEngine::instance().objectKey(
            ScriptEngine::instance().findObject("CamLinkCamera")));
        assert(ghostIndex >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->className == "Camera");
        assert(sawCamera && lastCamera.cameraMode == Camera::FlyMode);
        // Ten forward moves at 40 m/s, 32 ms each, from y = 20.
        auto* camera = EngineObjects::get<Camera>("CamLinkCamera");
        assert(std::abs(camera->transform[7] - (20.0f + 10 * 40.0f * 0.032f)) < 1e-3f);
        assert(std::abs(lastCamera.cameraPosition.x - 10.0f) < 1e-3f);
        assert(std::abs(lastCamera.cameraPosition.y - camera->transform[7]) < 1e-3f);
        assert(std::abs(lastCamera.cameraPosition.z - 30.0f) < 1e-3f);
        // GameConnection::setControlCameraFov: the control object takes the
        // fov (in its datablock's range) and the server forces it on the
        // client once, in whole degrees.
        float forcedFov = -1.0f;
        int forcedCount = 0;
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            if (pd.gameState.cameraFov >= 0.0f) { forcedFov = pd.gameState.cameraFov; ++forcedCount; }
        };
        script.ts()->execute("CamLinkClient.setControlCameraFov(60);");
        assert(std::abs(camera->cameraFov - 60.0f) < 1e-3f);
        script.ts()->execute("CamLinkCamera.setCameraFov(160); $shapeFovHigh = CamLinkCamera.getCameraFov();"
                             "CamLinkCamera.setCameraFov(2); $shapeFovLow = CamLinkCamera.getCameraFov();");
        assert(script.ts()->getGlobal("$shapeFovHigh").toFloat() == 120.0f);
        assert(script.ts()->getGlobal("$shapeFovLow").toFloat() == 5.0f);
        for (int i = 0; i < 4; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        assert(forcedCount == 1 && forcedFov == 60.0f);
    }
    {
        // A StaticShape running a script thread ghosts in the shipped layout
        // (sounds, then threads as sequence, state, direction, end): the
        // ghost after it in the same packet still reads.
        script.ts()->execute("datablock StaticShapeData(ThreadStation) { maxDamage = 1.0; shapeFile = \"turret_base_large.dts\"; };"
                             "new GameConnection(ThreadLinkClient);"
                             "new StaticShape(ThreadLinkShape) { dataBlock = ThreadStation; position = \"1 2 3\"; };"
                             "new Camera(ThreadLinkCamera) { position = \"4 5 6\"; };"
                              "new BeaconObject(ThreadLinkBeacon) { dataBlock = ThreadStation; position = \"7 8 9\"; };"
                              "ThreadLinkBeacon.setBeaconType(Friend); $beaconAfterInvalid = ThreadLinkBeacon.getBeaconType();"
                              "ThreadLinkBeacon.setBeaconType(friend); $beaconType = ThreadLinkBeacon.getBeaconType();");
        assert(script.ts()->getGlobal("$beaconAfterInvalid").toString() == "enemy");
        assert(script.ts()->getGlobal("$beaconType").toString() == "friend");
        auto* server = EngineObjects::get<GameConnection>("ThreadLinkClient");
        auto* shape = EngineObjects::get<ShapeBase>("ThreadLinkShape");
        assert(server && shape);
        const VMValue deploy=script.ts()->getNatives().at("shapebasedata::getdeploytransform")(
            {VMValue("ThreadStation"),VMValue("4 5 6"),VMValue("1 0 0")});
        float deployValues[7]{};
        assert(std::sscanf(deploy.toString().c_str(),"%f %f %f %f %f %f %f",&deployValues[0],&deployValues[1],
                           &deployValues[2],&deployValues[3],&deployValues[4],&deployValues[5],&deployValues[6])==7);
        assert(deployValues[0]==4&&deployValues[1]==5&&deployValues[2]==6);
        const auto deployMatrix=TorqueMath::parse(deploy.toString());
        const float deployUp[3]={0,0,1};
        float deployNormal[3]{};
        TorqueMath::mulV(deployMatrix,deployUp,deployNormal);
        assert(std::fabs(deployNormal[0]-1.0f)<1e-4f&&std::fabs(deployNormal[1])<1e-4f&&
               std::fabs(deployNormal[2])<1e-4f);
        script.ts()->execute("ThreadLinkShape.scopeWhenSensorVisible(true);");
        assert(shape->scopeWhenSensorVisible);
        script.ts()->execute("ThreadLinkShape.startFade(500,250,true);");
        assert(shape->fading&&shape->fadeOut);
        assert(std::fabs(shape->fadeTime-0.5f)<1e-6f&&std::fabs(shape->fadeDelay-0.25f)<1e-6f);
        shape->threads[0].sequence = 3;
        shape->threads[0].state = ShapeBase::ScriptThread::Pause;
        script.ts()->execute("$threadPlay = ThreadLinkShape.playThread(0);"
                             "$threadDirection = ThreadLinkShape.setThreadDir(0, false);"
                             "$threadPause = ThreadLinkShape.pauseThread(0);"
                             "$threadResume = ThreadLinkShape.playThread(0);"
                             "$threadStop = ThreadLinkShape.stopThread(0);"
                             "$threadPlayAgain = ThreadLinkShape.playThread(0);"
                             "$threadBadSlot = ThreadLinkShape.playThread(4);");
        assert(script.ts()->getGlobal("$threadPlay").toInt()==1);
        assert(script.ts()->getGlobal("$threadDirection").toInt()==1);
        assert(script.ts()->getGlobal("$threadPause").toInt()==1);
        assert(script.ts()->getGlobal("$threadResume").toInt()==1);
        assert(script.ts()->getGlobal("$threadStop").toInt()==1);
        assert(script.ts()->getGlobal("$threadPlayAgain").toInt()==1);
        assert(script.ts()->getGlobal("$threadBadSlot").toInt()==0);
        assert(!shape->setThreadSequence(0, 31)); // retail caps script-thread indices at 30
        assert(shape->threads[0].state==ShapeBase::ScriptThread::Play&&!shape->threads[0].forward);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        bool sawActiveImage=false;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
                else if (ev.classId == T2Demo::NetEventClassFirst + GameConnection::SetObjectActiveImage)
                    sawActiveImage = true;
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 500.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("ThreadLinkShape.scopeToClient(ThreadLinkClient); ThreadLinkBeacon.scopeToClient(ThreadLinkClient);"
                             "ThreadLinkCamera.scopeToClient(ThreadLinkClient);");
        for (int i = 0; i < 6; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        auto& engine = ScriptEngine::instance();
        const int shapeGhost = server->ghostIndex(engine.objectKey(engine.findObject("ThreadLinkShape")));
        const int cameraGhost = server->ghostIndex(engine.objectKey(engine.findObject("ThreadLinkCamera")));
        assert(shapeGhost >= 0 && cameraGhost >= 0);
        script.ts()->execute("ThreadLinkClient.setObjectActiveImage(ThreadLinkShape, 0);");
        server->checkPacketSend(now);
        client.checkPacketSend(now + 0.1);
        assert(sawActiveImage&&parser.getParseFault().empty());
        const GhostEntry* shapeEntry = parser.getGhostTracker().getGhost(shapeGhost);
        const GhostEntry* cameraEntry = parser.getGhostTracker().getGhost(cameraGhost);
        assert(shapeEntry && shapeEntry->className == "StaticShape");
        assert(cameraEntry && cameraEntry->className == "Camera");
        const int beaconGhost = server->ghostIndex(engine.objectKey(engine.findObject("ThreadLinkBeacon")));
        assert(beaconGhost >= 0 && parser.getGhostTracker().getGhost(beaconGhost)->className == "BeaconObject");
        assert(shapeEntry->threads[0].valid && shapeEntry->threads[0].sequence == 3 &&
               shapeEntry->threads[0].state == ShapeBase::ScriptThread::Play && !shapeEntry->threads[0].forward);
        {
            // Turret: the script's selectTarget hands it a target; the barrel
            // activates over activationMS, turns onto the target at
            // degPerSecPhi and fires once within the fire tolerances. The
            // ghost carries phi / 360 and the activation; the retail
            // capacitor recharges per tick up to maxCapacitorEnergy. The
            // stock shapes give the activate/elevate/turn sequences.
            FileSystem shapesFs;
            assert(shapesFs.init({base.string()}));
            auto* shapes = new Vl2Archive;
            assert(shapes->open(shapesPath.c_str()));
            shapesFs.addArchive(shapes);
            Engine::instance().filesys = &shapesFs;
            const auto* mpbWheels=wheeledVehicleWheelData("vehicle_land_mpbase.dts",1.6f);
            assert(mpbWheels&&mpbWheels->size()==6);
            for (int i=0;i<6;++i) {
                const auto& wheel=(*mpbWheels)[(size_t)i];
                assert(wheel.shapeIndex==i);
                assert(std::fabs(wheel.safePos.z-wheel.pos.z-1.6f)<1e-4f);
            }
            // The MPB's SpringN sequences have zero DTS duration but still
            // animate over normalized thread position; both endpoints differ.
            assert(std::any_of(mpbWheels->begin(),mpbWheels->end(),
                [](const WheeledVehicleObject::WheelData& wheel) { return std::fabs(wheel.spring.z)>1e-4f; }));
             const auto* mpbSmallTires=wheeledVehicleWheelData("vehicle_land_mpbase.dts",0.6f);
             assert(mpbSmallTires&&mpbSmallTires->size()==6&&mpbSmallTires!=mpbWheels);
            for (const auto& wheel:*mpbSmallTires)
                assert(std::fabs(wheel.safePos.z-wheel.pos.z-0.6f)<1e-4f);
            script.ts()->execute(
                "datablock LinearProjectileData(TurretTestBolt) { dryVelocity = 200; lifetimeMS = 3000; };"
                "datablock TurretData(TestTurretBase) { shapeFile = \"turret_base_large.dts\"; maxCapacitorEnergy = 50; };"
                "datablock TurretImageData(TestTurretBarrel) { shapeFile = \"turret_mortar_large.dts\"; "
                "  projectile = TurretTestBolt; activationMS = 320; attackRadius = 200; "
                "  stateName[0] = \"Ready\"; stateTransitionOnTriggerDown[0] = \"Fire\"; "
                "  stateName[1] = \"Fire\"; stateFire[1] = true; stateTransitionOnTriggerUp[1] = \"Ready\"; };"
                "datablock PlayerData(TurretVictimArmor) { mass = 90; boxSize = \"1.2 1.2 2.3\"; };"
                "function TestTurretBase::selectTarget(%this, %turret) { $turretSelects++; %turret.setTargetObject(TurretVictim.getId()); }"
                "new Player(TurretVictim) { dataBlock = TurretVictimArmor; };"
                "TurretVictim.setTransform(\"50 0 400 0 0 1 0\");"
                "new Turret(TestTurret) { dataBlock = TestTurretBase; initialBarrel = TestTurretBarrel; position = \"0 0 399\"; };"
                "TestTurret.setCapacitorRechargeRate(0.5);"
                "TestTurret.scopeToClient(ThreadLinkClient);"
                "$turretBarrel = TestTurret.getMountedImage(0).getName();");
            assert(script.ts()->getGlobal("$turretBarrel").toString() == "TestTurretBarrel");
            auto* turret = EngineObjects::get<TurretObject>("TestTurret");
            assert(turret && turret->state == TurretObject::Dormant);
            assert(std::fabs(turret->capacitorRechargeRate-0.5f)<1e-6f);
            bool fired = false;
            for (int i = 0; i < 60; ++i) {
                turret->processMove(nullptr);
                fired = fired || turret->getImageTriggerState(0);
            }
            assert(script.ts()->getGlobal("$turretSelects").toInt() > 0);
            assert(turret->state == TurretObject::Active && turret->activationLevel == 1.0f);
            assert(std::abs(turret->currPhi - 90.0f) < 1.0f);
            assert(fired && turret->getImageTriggerState(0));
            // The mount node follows the turn thread: the barrel faces +x.
            const auto mount = turret->getMountTransform(0);
            assert(mount[11] > 399.0f && mount[1] > 0.9f);
            {
                // TSShape::bounds in shape space (z up): the floor turret
                // stands on its origin.
                float lo[3], hi[3];
                assert(shapeFileBounds("turret_indoor_deployf.dts", lo, hi));
                assert(lo[2] > -0.05f && hi[2] > 0.8f && lo[1] < -0.4f);
            }
            script.ts()->execute("$turretTarget = TestTurret.getTargetObject(); $victimId = TurretVictim.getId();"
                                 "$capacitor = TestTurret.getCapacitorLevel();");
            assert(script.ts()->getGlobal("$turretTarget").toInt() == script.ts()->getGlobal("$victimId").toInt());
            assert(script.ts()->getGlobal("$capacitor").toInt() == 30);
            script.ts()->execute("TestTurret.setCapacitorLevel(7.9); $capacitor = TestTurret.getCapacitorLevel();");
            assert(script.ts()->getGlobal("$capacitor").toInt() == 7);
            assert(std::fabs(turret->capacitorLevel-7.9f)<1e-6f);
            script.ts()->execute("TestTurret.setCapacitorLevel(-7.9); $capacitor = TestTurret.getCapacitorLevel();");
            assert(script.ts()->getGlobal("$capacitor").toInt() == -7);
            assert(std::fabs(turret->capacitorLevel+7.9f)<1e-6f);
            for (int i = 0; i < 6; ++i, now += 0.2) {
                server->checkPacketSend(now);
                client.checkPacketSend(now + 0.1);
            }
            assert(parser.getParseFault().empty());
            const int turretGhost = server->ghostIndex(ScriptEngine::instance().objectKey(turret->script));
            assert(turretGhost >= 0);
            const GhostEntry* turretEntry = parser.getGhostTracker().getGhost(turretGhost);
            assert(turretEntry && turretEntry->className == "Turret" && turretEntry->hasTurretAim);
            assert(turretEntry->turretActivation == 1.0f && std::abs(turretEntry->turretPhi - 0.25f) < 0.005f);
            script.ts()->execute("TestTurret.setAutoFire(false); $turretTarget = TestTurret.getTargetObject();");
            assert(script.ts()->getGlobal("$turretTarget").toInt() == 0);
            for (const char* name : {"TestTurret", "TurretVictim"}) ScriptEngine::instance().deleteScriptObject(name);
            Engine::instance().filesys = nullptr;
        }
    }
    {
        // ShapeBase::thinkAboutLocking: a seeker image locks onto a hot target
        // in its cone after seekTime * (2 - heat), not onto a cold one.
        script.ts()->execute("datablock PlayerData(LockArmor) { mass = 90; maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; "
                              "shapeFile = \"light_male.dts\"; };"
                             "datablock ShapeBaseImageData(LockSeekImage) { isSeeker = true; seekRadius = 400; "
                             "  maxSeekAngle = 8; seekTime = 0.5; };"
                             "new Player(LockShooter) { dataBlock = LockArmor; };"
                             "new Player(LockHot) { dataBlock = LockArmor; };"
                             "new GameConnection(HeatConnection); HeatConnection.setControlObject(LockHot);"
                             "LockShooter.setTransform(\"0 0 500 0 0 1 0\"); LockHot.setTransform(\"0 60 500 0 0 1 0\");"
                             "LockShooter.mountImage(LockSeekImage, 0); LockHot.setHeat(1);");
        script.ts()->execute("LockHot.setHeat(1.5); $heatHigh = LockHot.getHeat();"
                             "LockHot.setHeat(-0.5); $heatLow = LockHot.getHeat();"
                             "LockHot.setHeat(1);");
        assert(script.ts()->getGlobal("$heatHigh").toFloat() == 1.0f);
        assert(script.ts()->getGlobal("$heatLow").toFloat() == 0.0f);
        auto* hot = EngineObjects::get<PlayerObject>("LockHot");
        assert(hot);
        auto* heatConnection = EngineObjects::get<GameConnection>("HeatConnection");
        assert(heatConnection);
        script.ts()->execute("$lockState = LockHot.getState();"
                              "$lockDamageLocation = LockHot.getDamageLocation(\"0 60 500\");"
                              "LockHot.disableMove(true);");
        const uint32_t beforePilotUpdate=heatConnection->controlObjectRevision();
        script.ts()->execute("LockHot.setPilot(true);");
        assert(heatConnection->controlObjectRevision()>beforePilotUpdate);
        assert(script.ts()->getGlobal("$lockState").toString() == "Move");
        assert(script.ts()->getGlobal("$lockDamageLocation").toString() == "legs front_left");
        assert(hot->state.disableMove && hot->pilot);
        script.ts()->execute("new ShapeBase(LockControlA); new ShapeBase(LockControlB);");
        auto* controlA = EngineObjects::get<ShapeBase>("LockControlA");
        auto* controlB = EngineObjects::get<ShapeBase>("LockControlB");
        assert(controlA && controlB && heatConnection);
        const uint32_t playerControlRevision = heatConnection->controlObjectRevision();
        script.ts()->execute("$lockSetControlA = LockHot.setControlObject(LockControlA);"
                             "$lockControlId = LockHot.getControlObject();");
        assert(script.ts()->getGlobal("$lockSetControlA").toInt() == 1);
        assert(script.ts()->getGlobal("$lockControlId").toInt() == ScriptEngine::instance().objectId(controlA->script));
        const std::string hotKey = ScriptEngine::instance().objectKey(hot->script);
        const std::string heatConnectionKey = ScriptEngine::instance().objectKey(heatConnection->script);
        assert(controlA->controllingObject == hotKey && controlA->controllingClient == heatConnectionKey);
        assert(!controlA->processesTicks() && heatConnection->controlObjectRevision() > playerControlRevision);
        script.ts()->execute("$lockSetControlB = LockHot.setControlObject(LockControlB);");
        assert(script.ts()->getGlobal("$lockSetControlB").toInt() == 1);
        assert(controlA->controllingObject.empty() && controlA->controllingClient.empty());
        assert(controlB->controllingObject == hotKey && controlB->controllingClient == heatConnectionKey);
        const uint32_t beforeInvalidControl=heatConnection->controlObjectRevision();
        script.ts()->execute("$lockInvalidControl = LockHot.setControlObject(NoSuchShape);"
                             "$lockClearedControl = LockHot.getControlObject();");
        assert(script.ts()->getGlobal("$lockInvalidControl").toInt() == 0);
        assert(script.ts()->getGlobal("$lockClearedControl").toInt() == 0);
        assert(heatConnection->controlObjectRevision()>beforeInvalidControl);
        assert(controlB->controllingObject.empty() && controlB->controllingClient.empty());
        script.ts()->execute("LockHot.setControlObject(LockControlA);");
        const uint32_t beforeClearControl = heatConnection->controlObjectRevision();
        script.ts()->execute("LockHot.clearControlObject();");
        assert(heatConnection->controlObjectRevision() > beforeClearControl);
        assert(controlA->controllingObject.empty() && controlA->controllingClient.empty());
        script.ts()->execute("new GameConnection(VoiceListener); new GameConnection(VoiceSpeaker);"
                             "new GameConnection(VoiceNoId);"
                             "VoiceListener.setVoiceChannels(1); VoiceListener.setVoiceDecodingMask(1);"
                             "VoiceSpeaker.setVoiceEncodingLevel(0);"
                             "$voiceEnabled = VoiceListener.listenEnabled();"
                             "$voiceCanListen = VoiceListener.canListenTo(VoiceSpeaker);"
                             "$voiceCannotListenToSelf = VoiceListener.canListenTo(VoiceListener);"
                             "$voiceInitialState = VoiceListener.getListenState(VoiceSpeaker);"
                             "VoiceListener.listenTo(VoiceSpeaker, false);"
                             "$voiceMutedState = VoiceListener.getListenState(VoiceSpeaker);"
                             "VoiceListener.listenToAll(); $voiceAllState = VoiceListener.getListenState(VoiceSpeaker);"
                             "VoiceListener.listenToNone(); $voiceNoneState = VoiceListener.getListenState(VoiceSpeaker);"
                             "VoiceListener.listenTo(VoiceSpeaker, true);"
                             "$voiceUnmutedState = VoiceListener.getListenState(VoiceSpeaker);"
                             "VoiceListener.setVoiceDecodingMask(0);"
                             "$voiceCodecRejected = VoiceListener.canListenTo(VoiceSpeaker);"
                             "VoiceListener.setVoiceChannels(99);");
        assert(script.ts()->getGlobal("$voiceEnabled").toInt() == 1);
        assert(script.ts()->getGlobal("$voiceCanListen").toInt() == 1);
        assert(script.ts()->getGlobal("$voiceCannotListenToSelf").toInt() == 0);
        assert(script.ts()->getGlobal("$voiceInitialState").toInt() == 1);
        assert(script.ts()->getGlobal("$voiceMutedState").toInt() == 0);
        assert(script.ts()->getGlobal("$voiceAllState").toInt() == 1);
        assert(script.ts()->getGlobal("$voiceNoneState").toInt() == 0);
        assert(script.ts()->getGlobal("$voiceUnmutedState").toInt() == 1);
        assert(script.ts()->getGlobal("$voiceCodecRejected").toInt() == 0);
        auto* voiceListener = EngineObjects::get<GameConnection>("VoiceListener");
        auto* voiceNoId = EngineObjects::get<GameConnection>("VoiceNoId");
        assert(voiceListener && voiceListener->maxVoiceChannels == GameConnection::MaxVoiceChannels);
        assert(voiceNoId);
        voiceNoId->releaseVoiceId();
        assert(!voiceListener->wouldListenTo[0]);
        script.ts()->execute("$voiceNoIdListenState = VoiceListener.getListenState(VoiceNoId);"
                             "$voiceNoIdCanListen = VoiceListener.canListenTo(VoiceNoId);"
                             "VoiceListener.listenTo(VoiceNoId, false);");
        assert(script.ts()->getGlobal("$voiceNoIdListenState").toInt() == 0);
        assert(script.ts()->getGlobal("$voiceNoIdCanListen").toInt() == 0);
        assert(!voiceListener->wouldListenTo[0]);
        script.ts()->execute("VoiceListener.setVoiceChannels(0); $voiceDisabled = VoiceListener.listenEnabled();");
        assert(script.ts()->getGlobal("$voiceDisabled").toInt() == 0);
        assert(voiceListener->maxVoiceChannels == 0);
        assert(voiceListener->voiceDecodingMask == 0);
        assert(EngineObjects::get<GameConnection>("VoiceSpeaker")->voiceEncodingLevel == 0);
        script.ts()->execute("VoiceListener.setSensorGroup(2); $voiceSensorGroup = VoiceListener.getSensorGroup();"
                             "VoiceListener.setSensorGroup(32); $voiceInvalidSensorGroup = VoiceListener.getSensorGroup();"
                             "$dataBlocksInitiallyReceived = VoiceListener.getReceivedDataBlocks();"
                             "VoiceListener.setReceivedDataBlocks(true);"
                             "$dataBlocksNowReceived = VoiceListener.getReceivedDataBlocks();"
                             "VoiceListener.setReceivedDataBlocks(false);"
                             "$dataBlocksCleared = VoiceListener.getReceivedDataBlocks();"
                              "$commanderScopeBefore = VoiceListener.isScopingCommanderMap();"
                              "VoiceListener.scopeCommanderMap(true);"
                              "$commanderScopeAfter = VoiceListener.isScopingCommanderMap();"
                              "$vehicleTeleportDefault = VoiceListener.isVehicleTeleportEnabled();"
                              "VoiceListener.setVehicleTeleportEnabled(false);"
                              "$vehicleTeleportDisabled = VoiceListener.isVehicleTeleportEnabled();"
                              "VoiceListener.setVehicleTeleportEnabled(true);"
                              "$vehicleTeleportEnabled = VoiceListener.isVehicleTeleportEnabled();");
        assert(script.ts()->getGlobal("$voiceSensorGroup").toInt() == 2);
        assert(script.ts()->getGlobal("$voiceInvalidSensorGroup").toInt() == 2);
        assert(script.ts()->getGlobal("$dataBlocksInitiallyReceived").toInt() == 0);
        assert(script.ts()->getGlobal("$dataBlocksNowReceived").toInt() == 1);
        assert(script.ts()->getGlobal("$dataBlocksCleared").toInt() == 0);
        assert(script.ts()->getGlobal("$commanderScopeBefore").toInt() == 0);
        assert(script.ts()->getGlobal("$commanderScopeAfter").toInt() == 1);
        assert(script.ts()->getGlobal("$vehicleTeleportDefault").toInt() == 1);
        assert(script.ts()->getGlobal("$vehicleTeleportDisabled").toInt() == 0);
        assert(script.ts()->getGlobal("$vehicleTeleportEnabled").toInt() == 1);
        assert(voiceListener->vehicleTeleportEnabled);
        script.ts()->execute("new AIConnection(AuditAIConnection);"
                             "$voiceIsAI = VoiceListener.isAIControlled();"
                             "$newConnectionIsAI = AuditAIConnection.isAIControlled();");
        assert(script.ts()->getGlobal("$voiceIsAI").toInt() == 0);
        assert(script.ts()->getGlobal("$newConnectionIsAI").toInt() == 1);
        auto* auditAI = EngineObjects::get<AIConnection>("AuditAIConnection");
        assert(auditAI);
        script.ts()->execute("$auditAINoTaskId = AuditAIConnection.getTaskId();"
                             "$auditAINoTaskName = AuditAIConnection.getTaskName();"
                             "$auditAINoTaskTime = AuditAIConnection.getTaskTime();"
                             "$auditAINoTargetInSight = AuditAIConnection.targetInSight();"
                             "$auditAINoTargetInRange = AuditAIConnection.targetInRange();");
        assert(script.ts()->getGlobal("$auditAINoTaskId").toInt() == -1);
        assert(script.ts()->getGlobal("$auditAINoTaskName").toString().empty());
        assert(script.ts()->getGlobal("$auditAINoTaskTime").toInt() == 0);
        assert(script.ts()->getGlobal("$auditAINoTargetInSight").toInt() == 0);
        assert(script.ts()->getGlobal("$auditAINoTargetInRange").toInt() == 0);
        script.ts()->execute("AuditAIConnection.setSkillLevel(1.5);"
                             "$auditAISkill = AuditAIConnection.getSkillLevel();"
                             "$auditAIAimResult = AuditAIConnection.aimAt(\"1 2 3\", -5);"
                             "$auditAIAimLocation = AuditAIConnection.getAimLocation();"
                             "AuditAIConnection.setDetectPeriod(350);"
                             "$auditAIDetectPeriod = AuditAIConnection.getDetectPeriod();");
        assert(script.ts()->getGlobal("$auditAISkill").toFloat() == 1.0f);
        assert(script.ts()->getGlobal("$auditAIAimResult").toInt() == 1);
        assert(script.ts()->getGlobal("$auditAIAimLocation").toString() == "1.000000 2.000000 3.000000");
        assert(script.ts()->getGlobal("$auditAIDetectPeriod").toInt() == 350);
        script.ts()->execute("AuditAIConnection.setWeaponInfo(ReasonConnection, 5, 20);");
        assert(!auditAI->projectileData());
        script.ts()->execute("AuditAIConnection.setWeaponInfo(\"NoAmmo\", 5, 20);");
        assert(!auditAI->projectileData());
        script.ts()->execute("$auditAIPathDistance = AuditAIConnection.getPathDistance(\"4 5 6\", \"1 1 2\");"
                             "$auditAIPathRemaining = AuditAIConnection.pathDistRemaining(50);"
                             "$auditAILOSLocation = AuditAIConnection.getLOSLocation(\"1 2 3\");"
                             "$auditAIHideLocation = AuditAIConnection.getHideLocation(\"4 5 6\", 10, \"-1 -1 -1\", 0);");
        assert(std::abs(script.ts()->getGlobal("$auditAIPathDistance").toFloat() - 13.0f) < 0.001f);
        assert(script.ts()->getGlobal("$auditAIPathRemaining").toFloat() == 0.0f);
        assert(script.ts()->getGlobal("$auditAILOSLocation").toString() == "1.000000 2.000000 3.000000");
        assert(script.ts()->getGlobal("$auditAIHideLocation").toString() == "4.000000 5.000000 6.000000");
        script.ts()->execute("$auditAIHasLOS = AuditAIConnection.hasLOSToClient(999);"
                             "$auditAIClientLOSTime = AuditAIConnection.getClientLOSTime(999);"
                             "$auditAIDetectLocation = AuditAIConnection.getDetectLocation(999);");
        assert(script.ts()->getGlobal("$auditAIHasLOS").toInt() == 0);
        assert(script.ts()->getGlobal("$auditAIClientLOSTime").toInt() == (int)(SimState::simTime() * 1000.0));
        assert(script.ts()->getGlobal("$auditAIDetectLocation").toString() == "0.000000 0.000000 0.000000");
        script.ts()->setGlobal("$auditHeatConnectionId", VMValue(ScriptEngine::instance().objectId(heatConnection->script)));
        script.ts()->execute("AuditAIConnection.clientDetected($auditHeatConnectionId);"
                             "$auditAIDetectedLOS = AuditAIConnection.hasLOSToClient($auditHeatConnectionId);"
                             "$auditAIDetectedLocation = AuditAIConnection.getDetectLocation($auditHeatConnectionId);");
        assert(script.ts()->getGlobal("$auditAIDetectedLOS").toInt() == 1);
        assert(script.ts()->getGlobal("$auditAIDetectedLocation").toString() != "0.000000 0.000000 0.000000");
        script.ts()->execute("AuditAIConnection.stepMove(\"10 20 30\", 0.1, 4);"
                             "$auditAIMounting = AuditAIConnection.isMountingVehicle();"
                             "AuditAIConnection.stop();"
                             "$auditAINotMounting = AuditAIConnection.isMountingVehicle();");
        assert(script.ts()->getGlobal("$auditAIMounting").toInt() == 1);
        assert(script.ts()->getGlobal("$auditAINotMounting").toInt() == 0);
        script.ts()->execute("new ShapeBase(AIAuditTarget);"
                             "AuditAIConnection.setTargetObject(AIAuditTarget, 40, \"Repair\");"
                             "$auditAITarget = AuditAIConnection.getTargetObject();"
                             "AuditAIConnection.setTargetObject(NoSuchShape);"
                             "$auditAITargetCleared = AuditAIConnection.getTargetObject();");
        auto* aiTarget = EngineObjects::get<ShapeBase>("AIAuditTarget");
        assert(aiTarget);
        assert(script.ts()->getGlobal("$auditAITarget").toInt() == ScriptEngine::instance().objectId(aiTarget->script));
        assert(script.ts()->getGlobal("$auditAITargetCleared").toInt() == -1);
        script.ts()->execute("AuditAIConnection.setEngageTarget(HeatConnection);"
                             "$auditAIEngageTarget = AuditAIConnection.getEngageTarget();"
                             "AuditAIConnection.setEngageTarget(ReasonConnection);"
                             "$auditAIEngageTargetCleared = AuditAIConnection.getEngageTarget();");
        assert(script.ts()->getGlobal("$auditAIEngageTarget").toInt() ==
               ScriptEngine::instance().objectId(heatConnection->script));
        assert(script.ts()->getGlobal("$auditAIEngageTargetCleared").toInt() == -1);
        script.ts()->execute("AuditAIConnection.setVictim(HeatConnection, LockHot);"
                             "$auditAIVictimCorpse = AuditAIConnection.getVictimCorpse();"
                             "$auditAIVictimTime = AuditAIConnection.getVictimTime();");
        assert(auditAI && hot);
        assert(script.ts()->getGlobal("$auditAIVictimCorpse").toInt() == ScriptEngine::instance().objectId(hot->script));
        assert(script.ts()->getGlobal("$auditAIVictimTime").toInt() == auditAI->getVictimTime());
        script.ts()->execute("AuditAIConnection.stepIdle(\"0 0 0\");"
                             "$auditAIStepName = AuditAIConnection.getStepName();"
                             "$auditAIStepStatus = AuditAIConnection.getStepStatus();"
                             "AuditAIConnection.stepEscort(NoSuchConnection);"
                             "$auditAIStepEscortMissing = AuditAIConnection.getStepName();"
                             "AuditAIConnection.clearStep();"
                             "$auditAIStepClearedName = AuditAIConnection.getStepName();"
                             "$auditAIStepClearedStatus = AuditAIConnection.getStepStatus();");
        assert(script.ts()->getGlobal("$auditAIStepName").toString() == "AIStepIdlePatrol");
        assert(script.ts()->getGlobal("$auditAIStepStatus").toString() == "InProgress");
        assert(script.ts()->getGlobal("$auditAIStepEscortMissing").toString() == "NONE");
        assert(script.ts()->getGlobal("$auditAIStepClearedName").toString() == "NONE");
        assert(script.ts()->getGlobal("$auditAIStepClearedStatus").toString() == "Finished");
        script.ts()->execute("AuditAIConnection.stepEngage(HeatConnection);");
        assert(auditAI->step() && std::string(auditAI->getStepName()) == "AIStepEngage");
        script.ts()->execute("AuditAIConnection.stepEngage(HeatConnection);");
        assert(auditAI->step() && std::string(auditAI->getStepName()) == "AIStepEngage");
        script.ts()->execute("AuditAIConnection.stepEngage(NoSuchConnection);");
        assert(!auditAI->step());
        script.ts()->execute("AuditAIConnection.stepJet(\"5 6 7\");"
                             "$auditAIStepJetName = AuditAIConnection.getStepName();");
        assert(script.ts()->getGlobal("$auditAIStepJetName").toString() == "AIStepJet");
        script.ts()->execute("AuditAIConnection.stepIdle(\"0 0 0\");");
        AIStep* rangeStepBeforeInvalidTarget = auditAI->step();
        assert(rangeStepBeforeInvalidTarget);
        script.ts()->execute("AuditAIConnection.stepRangeObject(ReasonConnection, NoAmmo, 5, 20);");
        assert(auditAI->step() == rangeStepBeforeInvalidTarget);
        script.ts()->execute("$auditAITaskId = AuditAIConnection.addTask(\"AuditTask\");");
        const int auditTaskId = script.ts()->getGlobal("$auditAITaskId").toInt();
        const std::string auditTaskKey = std::to_string(auditTaskId);
        assert(ScriptEngine::instance().findObject(auditTaskKey.c_str()));
        const size_t taskLogSize = Console::instance().getLog().size();
        script.ts()->execute("AuditAIConnection.listTasks();");
        assert(Console::instance().getLog().size() == taskLogSize + 1);
        assert(Console::instance().getLog().back().find(std::to_string(auditTaskId) + ": AuditTask") !=
               std::string::npos);
        script.ts()->execute("AuditAIConnection.removeTask($auditAITaskId);");
        assert(!ScriptEngine::instance().findObject(auditTaskKey.c_str()));
        script.ts()->execute("$auditAITaskId = AuditAIConnection.addTask(\"AuditTaskClear\");"
                             "AuditAIConnection.clearTasks();");
        const std::string clearedAuditTaskKey = std::to_string(script.ts()->getGlobal("$auditAITaskId").toInt());
        assert(!ScriptEngine::instance().findObject(clearedAuditTaskKey.c_str()));
        script.ts()->execute("$auditAICycleTaskId = AuditAIConnection.addTask(\"AuditCycleTask\");"
                             "AuditAIConnection.stepIdle(\"1 2 3\");"
                             "AuditAIConnection.missionCycleCleanup();"
                             "$auditAICycleStep = AuditAIConnection.getStepName();");
        const std::string cycleTaskKey = std::to_string(script.ts()->getGlobal("$auditAICycleTaskId").toInt());
        assert(!ScriptEngine::instance().findObject(cycleTaskKey.c_str()));
        assert(script.ts()->getGlobal("$auditAICycleStep").toString() == "NONE");
        script.ts()->setGlobal("$auditAIDropCalls", VMValue(0));
        script.ts()->execute("function AuditDropConnection::onAIDrop() { $auditAIDropCalls++; }"
                             "new AIConnection(AuditDropConnection); AuditDropConnection.drop();");
        assert(script.ts()->getGlobal("$auditAIDropCalls").toInt() == 1);
        assert(!ScriptEngine::instance().findObject("AuditDropConnection"));
        script.ts()->execute("VoiceListener.setBlackOut(true, 0);");
        assert(voiceListener->getBlackOut() == 1.0f);
        script.ts()->execute("VoiceListener.setBlackOut(false, 0);");
        assert(voiceListener->getBlackOut() == 0.0f);
        script.ts()->execute("new GameConnection(ReasonConnection);"
                             "ReasonConnection.setDisconnectReason(\"server shutdown\");");
        auto* reasonConnection = EngineObjects::get<GameConnection>("ReasonConnection");
        assert(reasonConnection);
        assert(reasonConnection->script->internals["__disconnectReason"].toString() == "server shutdown");
        const std::string longDisconnectReason(300, 'x');
        script.ts()->setGlobal("$longDisconnectReason", VMValue(longDisconnectReason));
        script.ts()->execute("ReasonConnection.setDisconnectReason($longDisconnectReason);");
        assert(reasonConnection->script->internals["__disconnectReason"].toString() ==
               longDisconnectReason.substr(0, 255));
        script.ts()->execute("new GameConnection(BlackoutConnection);"
                             "BlackoutConnection.setBlackOut(true, 0);");
        auto* blackoutConnection=EngineObjects::get<GameConnection>("BlackoutConnection");
        assert(blackoutConnection&&blackoutConnection->getBlackOut()==1.0f);
        script.ts()->execute("BlackoutConnection.setBlackOut(false, 0);");
        assert(blackoutConnection->getBlackOut()==0.0f);
        script.ts()->execute("new GameConnection(VoiceAudioConnection);"
                             "datablock AudioDescription(VoiceAudioDescription) { is3D = true; };"
                             "datablock AudioProfile(VoiceAudioProfile) { filename = \"fx/misc/thunder.wav\"; "
                             "description = VoiceAudioDescription; };");
        auto* voiceAudioConnection = EngineObjects::get<GameConnection>("VoiceAudioConnection");
        assert(voiceAudioConnection);
        script.ts()->execute("$play2DInvalidProfile = VoiceAudioConnection.play2D(ReasonConnection);"
                             "$play2DProfile = VoiceAudioConnection.play2D(VoiceAudioProfile);"
                             "$play3DInvalidProfile = VoiceAudioConnection.play3D(ReasonConnection, \"0 0 0 0 0 1 0\");"
                             "$play3DProfile = VoiceAudioConnection.play3D(VoiceAudioProfile, \"0 0 0 0 0 1 0\");");
        assert(script.ts()->getGlobal("$play2DInvalidProfile").toInt() == 0);
        assert(script.ts()->getGlobal("$play2DProfile").toInt() == 1);
        assert(script.ts()->getGlobal("$play3DInvalidProfile").toInt() == 0);
        assert(script.ts()->getGlobal("$play3DProfile").toInt() == 1);
        assert(voiceAudioConnection->orderedEventCount() == 2);
        std::vector<uint8_t> audioPacket;
        voiceAudioConnection->deliver = [&](const std::vector<uint8_t>& packet) { audioPacket = packet; };
        voiceAudioConnection->checkPacketSend(500.0);
        assert(!audioPacket.empty());
        DemoParser audioParser;
        const PacketData audioData=audioParser.parsePacket(audioPacket.data(),audioPacket.size(),-1);
        assert(audioParser.getParseFault().empty());
        int audio2D=0,audio3D=0;
        const int audioProfileId=ScriptEngine::instance().objectId(
            ScriptEngine::instance().findObject("VoiceAudioProfile"))-(int)DataBlockPack::ObjectIdFirst;
        for (const auto& event:audioData.events) {
            if (event.classId==T2Demo::NetEventClassFirst+17) {
                ++audio2D;
                assert(event.directAudioProfile&&event.audioProfileId==audioProfileId);
            } else if (event.classId==T2Demo::NetEventClassFirst+18) {
                ++audio3D;
                assert(event.directAudioProfile&&event.audioProfileId==audioProfileId&&event.hasAudioPosition);
                assert(event.audioPosition.x==0.0f&&event.audioPosition.y==0.0f&&event.audioPosition.z==0.0f);
            }
        }
        assert(audio2D==1&&audio3D==1);
        script.ts()->execute("new GameConnection(MissionCRCServer); new GameConnection(MissionCRCClient);");
        auto* crcServer = EngineObjects::get<GameConnection>("MissionCRCServer");
        auto* crcClient = EngineObjects::get<GameConnection>("MissionCRCClient");
        assert(crcServer && crcClient);
        crcClient->isServer = false;
        script.ts()->execute("MissionCRCServer.setMissionCRC(1234); MissionCRCClient.setMissionCRC(1234);");
        assert(crcServer->orderedEventCount() == 0);
        assert(crcClient->orderedEventCount() == 1);
        script.ts()->execute("$serverHomingCount = MissionCRCServer.getHomingCount();"
                             "$clientHomingCount = MissionCRCClient.getHomingCount();");
        assert(script.ts()->getGlobal("$serverHomingCount").toInt() == 0);
        assert(script.ts()->getGlobal("$clientHomingCount").toInt() == -1);
        script.ts()->execute("MissionCRCServer.sendTargetToServer(-1, \"1 2 3\");");
        assert(crcServer->orderedEventCount() == 0);
        script.ts()->execute("MissionCRCClient.sendTargetToServer(-1, \"1 2 3\");");
        assert(crcClient->orderedEventCount() == 2);
        script.ts()->execute("MissionCRCClient.sendTargetToServer(-2, \"1 2 3\");");
        assert(crcClient->orderedEventCount() == 2);
        crcClient->deliver = [crcServer](const std::vector<uint8_t>& packet) {
            crcServer->receivePacket(packet.data(), packet.size());
        };
        crcClient->checkPacketSend(100.0);
        script.ts()->execute("MissionCRCClient.sendTargetToServer(42, \"7 8 9\");");
        crcClient->checkPacketSend(101.0);
        script.ts()->execute("$receivedTargetId = MissionCRCServer.getTargetId();"
                             "$receivedTargetPos = MissionCRCServer.getTargetPos();");
        assert(script.ts()->getGlobal("$receivedTargetId").toInt() == 42);
        assert(script.ts()->getGlobal("$receivedTargetPos").toString() == "7.000000 8.000000 9.000000");
        auto* dataBlockGroup = ScriptEngine::instance().findObject("DataBlockGroup");
        assert(dataBlockGroup);
        const size_t dataBlockCount = (size_t)dataBlockGroup->internals["__childCount"].toInt();
        assert(dataBlockCount > 0);
        const size_t dataBlockEventsBefore = crcServer->orderedEventCount();
        script.ts()->execute("MissionCRCServer.transmitDataBlocks(77);");
        assert(crcServer->dataBlockSequence == 77);
        assert(crcServer->orderedEventCount() == dataBlockEventsBefore + std::min<size_t>(
            dataBlockCount, GameConnection::DataBlockQueueCount));
        crcServer->activateGhosting();
        const size_t ghostResetQueueBefore = crcServer->orderedEventCount();
        script.ts()->execute("MissionCRCServer.resetGhosting();");
        assert(!crcServer->isGhosting());
        assert(crcServer->orderedEventCount() == ghostResetQueueBefore + 1);
        FileSystem playerFileSystem;
        assert(playerFileSystem.init({dataRoot.string()}));
        auto* playerShapes = new Vl2Archive;
        assert(playerShapes->open(shapesPath.c_str()));
        playerFileSystem.addArchive(playerShapes);
        Engine::instance().filesys = &playerFileSystem;
        const auto& armSequences = hot->actionNames();
        auto armSequence = std::find_if(armSequences.begin(), armSequences.end(),
            [](const std::string& name) { return !name.empty(); });
        assert(armSequence != armSequences.end());
        const std::string armName = *armSequence;
        script.ts()->execute("$armFirst = LockHot.setArmThread(\""+armName+"\");"
                             "$armRepeat = LockHot.setArmThread(\""+armName+"\");");
        assert(script.ts()->getGlobal("$armFirst").toInt() == 1);
        assert(script.ts()->getGlobal("$armRepeat").toInt() == 0);
        Engine::instance().filesys = nullptr;
        script.ts()->execute("LockHot.setInvincibleMode(5, 2);");
        auto* shooter = EngineObjects::get<PlayerObject>("LockShooter");
        assert(shooter);
        const auto originalShooterTransform=shooter->transform;
        ClientMoveIn still;
        still.exact = true;
        hot->action = 8;
        hot->actionHold = true;
        hot->actionFirstPerson = false;
        hot->armAction = 2;
        TorqueBitWriter actionUpdate;
        GameConnection actionConnection;
        hot->packUpdate(actionConnection,
                        static_cast<uint32_t>(PlayerObject::ActionMask) |
                            static_cast<uint32_t>(ShapeBase::InvincibleMask),
                        actionUpdate);
        V12BitStream actionStream(actionUpdate.data().data(), actionUpdate.data().size());
        V12::PlayerGhostState actionState;
        assert(V12::readPlayerGhostPayload(actionStream, false, {}, &actionState));
        assert(actionState.hasActionAnim && actionState.actionAnim == 8 && actionState.actionHoldAtEnd);
        assert(!actionState.actionFirstPerson && actionState.hasArmAction && actionState.armAction == 2);
        assert(actionState.hasInvincible && actionState.invincibleTime == 5.0f && actionState.invincibleSpeed == 2.0f);
        const auto priorMotion = hot->state;
        hot->state.velocity = {3.0f, -4.0f, 12.0f};
        hot->state.yaw = 1.25f;
        hot->state.falling = true;
        hot->state.jetting = true;
        auto packMotion = [&](uint32_t mask) {
            TorqueBitWriter writer;
            hot->packUpdate(actionConnection, mask, writer);
            V12BitStream stream(writer.data().data(), writer.data().size());
            V12::PlayerGhostState result;
            assert(V12::readPlayerGhostPayload(stream, false, {}, &result));
            return result;
        };
        auto readFlight = [&](bool hasEnergy, float energy, bool hasPosition = false) {
            TorqueBitWriter writer;
            writer.writeFlag(false); // GameBase datablock
            writer.writeFlag(false); // ShapeBase target
            writer.writeFlag(false); // ShapeBase masks
            writer.writeFlag(true); // Vehicle jetting
            writer.writeFlag(false); // non-control ghost
            writer.writeFloat(0.25f, 9);
            writer.writeFloat(0.75f, 9);
            for (int i = 0; i < 3; ++i) writer.writeFlag(false); // absent yaw/pitch/roll deltas
            for (int i = 0; i < 3; ++i) writer.writeInt(16, 6); // centered move axes
            for (int i = 0; i < 7; ++i) writer.writeFlag(false); // freeLook and triggers
            writer.writeFlag(false); // frozen
            if (writer.writeFlag(hasPosition)) {
                writer.writeInt(3, 2); // absolute PositionMask, then unit quaternion
                for (float v : {5.0f, 7.0f, -9.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                28.0f, -64.0f, 16.0f, 1.0f, 2.0f, 3.0f})
                    writer.writeF32(v);
            }
            if (writer.writeFlag(hasEnergy)) writer.writeFloat(energy, 8);
            writer.writeFlag(false); // FlyingVehicle control shortcut
            writer.writeFlag(false); // create height
            writer.writeInt(hasPosition ? 2 : 0, 3); // bottom or forward thrust
            writer.writeInt(0x1a, 5);
            V12BitStream stream(writer.data().data(), writer.data().size());
            V12::PlayerGhostState decoded;
            assert(V12::readGhostPayload(stream, 10, false, {}, &decoded));
            assert(stream.readUnsigned(5) == 0x1a);
            return decoded;
        };
        const auto charged = readFlight(true, 0.6f, true);
        assert(charged.hasLinearMomentum && charged.linearMomentum.x == 28.0f &&
               charged.linearMomentum.y == -64.0f && charged.linearMomentum.z == 16.0f);
        assert(charged.hasThrustDirection && charged.thrustDirection == 2);
        assert(charged.hasPosition && charged.position.z == -9.0f);
        assert(charged.hasSteering && charged.steeringYaw < 0.0f);
        assert(charged.hasVehicleState && charged.hasJetting && charged.jetting);
        assert(charged.hasEnergy && std::abs(charged.energy - 60.0f) < 0.5f);
        const auto steering = readFlight(false, 0.0f);
        assert(!steering.hasEnergy && steering.steeringYaw == charged.steeringYaw);
        const auto coast = V12::mergePlayerGhostState(charged, steering);
        assert(coast.energy == charged.energy && coast.linearMomentum.y == -64.0f);
        assert(!steering.hasLinearMomentum && coast.hasThrustDirection && coast.thrustDirection == 0);
        assert(V12::mergePlayerGhostState(charged, readFlight(true, 0.0f)).energy == 0.0f);
        const auto inMotion = packMotion(PlayerObject::MoveMask);
        assert(inMotion.hasMovement && inMotion.hasVelocity && inMotion.hasJetting);
        assert(inMotion.falling && inMotion.jetting);
        assert(std::fabs(inMotion.velocity.x - 3.0f) < 0.06f);
        assert(std::fabs(inMotion.velocity.y + 4.0f) < 0.06f);
        assert(std::fabs(inMotion.velocity.z - 12.0f) < 0.06f);
        assert(std::fabs(inMotion.bodyYaw - 1.25f) < 0.05f);
        assert(!actionState.hasMovement && !actionState.hasVelocity && !actionState.hasJetting);
        const auto sparse = V12::mergePlayerGhostState(inMotion, actionState);
        assert(sparse.falling && sparse.jetting && sparse.velocity.z == inMotion.velocity.z);
        hot->state.velocity = {};
        hot->state.falling = hot->state.jetting = false;
        const auto stopped = V12::mergePlayerGhostState(sparse, packMotion(PlayerObject::MoveMask));
        assert(stopped.hasVelocity && stopped.velocity.x == 0.0f && stopped.velocity.y == 0.0f &&
               stopped.velocity.z == 0.0f && !stopped.falling && !stopped.jetting);
        hot->state = priorMotion;
        hot->action = -1;
        hot->actionHold = false;
        hot->actionFirstPerson = true;
        hot->armAction = -1;
        assert(heatConnection && heatConnection->controlObject() == ScriptEngine::instance().objectKey(hot->script));
        uint32_t controlModifyRevision = heatConnection->controlObjectRevision();
        script.ts()->execute("LockHot.setEnergyLevel(25);");
        assert(hot->energy == 25.0f);
        assert(heatConnection->controlObjectRevision() == ++controlModifyRevision);
        script.ts()->execute("LockHot.setRechargeRate(4.5);");
        assert(hot->rechargeRate == 4.5f);
        assert(heatConnection->controlObjectRevision() == ++controlModifyRevision);
        script.ts()->execute("LockHot.setVelocity(\"1 2 3\");");
        assert(hot->state.velocity.x == 1.0f && hot->state.velocity.y == 2.0f && hot->state.velocity.z == 3.0f);
        assert(heatConnection->controlObjectRevision() == ++controlModifyRevision);
        script.ts()->execute("$impulseResult = LockHot.applyImpulse(\"0 0 0\", \"2 0 0\");");
        assert(script.ts()->getGlobal("$impulseResult").toInt() == 1);
        assert(hot->state.velocity.x > 1.0f);
        assert(heatConnection->controlObjectRevision() == ++controlModifyRevision);
        // Both fall together (no ground here), the target staying in the cone.
        for (int i = 0; i < 40; ++i) {
            shooter->processMove(&still);
            hot->processMove(nullptr);
        }
        script.ts()->execute("$lockedOn = LockShooter.getLockedTarget(); $isLocked = LockShooter.isLocked();"
                             "$hotId = LockHot.getId();");
        assert(script.ts()->getGlobal("$isLocked").toInt() == 1);
        assert(script.ts()->getGlobal("$lockedOn").toInt() == script.ts()->getGlobal("$hotId").toInt());
        script.ts()->execute("LockHot.setHeat(0);");
        for (int i = 0; i < 4; ++i) {
            shooter->processMove(&still);
            hot->processMove(nullptr);
        }
        script.ts()->execute("$isLocked = LockShooter.isLocked();");
        assert(script.ts()->getGlobal("$isLocked").toInt() == 0);
        // ShapeBase::setLockedTarget: a shape locks (true), an unknown id
        // unlocks (false), 0 unlocks (true).
        script.ts()->execute("$set = LockShooter.setLockedTarget(LockHot.getId()); $lockedOn = LockShooter.getLockedTarget();");
        assert(script.ts()->getGlobal("$set").toInt() == 1);
        assert(script.ts()->getGlobal("$lockedOn").toInt() == script.ts()->getGlobal("$hotId").toInt());
        script.ts()->execute("$set = LockShooter.setLockedTarget(999999); $isLocked = LockShooter.isLocked();");
        assert(script.ts()->getGlobal("$set").toInt() == 0 && script.ts()->getGlobal("$isLocked").toInt() == 0);
        script.ts()->execute("$set = LockShooter.setLockedTarget(0);");
        assert(script.ts()->getGlobal("$set").toInt() == 1);
        shooter->transform[3]=0.0f; shooter->transform[7]=0.0f; shooter->transform[11]=500.0f;
        script.ts()->execute("$feetDamage = LockShooter.getDamageLocation(\"0 0 500\");"
                             "$torsoDamage = LockShooter.getDamageLocation(\"0 0 501.5\");"
                             "$headDamage = LockShooter.getDamageLocation(\"0 0 502.2\");");
        assert(script.ts()->getGlobal("$feetDamage").toString()=="legs front_left");
        assert(script.ts()->getGlobal("$torsoDamage").toString()=="torso front_left");
        assert(script.ts()->getGlobal("$headDamage").toString()=="head middle_middle");
        VMValue dismountResult;
        assert(utilityScript->callObjectMethod("LockShooter","checkDismountPoint",
            {VMValue("1000 1000 500"),VMValue("1010 1000 500")},&dismountResult));
        assert(dismountResult.toInt()==1);
        utilityScript->execute("new StaticShape(DismountObstacle) { position = \"1010 1000 500\"; };");
        assert(utilityScript->callObjectMethod("LockShooter","checkDismountPoint",
            {VMValue("1000 1000 500"),VMValue("1010 1000 500")},&dismountResult));
        assert(dismountResult.toInt()==0);
        if (providerEngine.findObject("DismountObstacle"))
            providerEngine.deleteScriptObject("DismountObstacle");
        // SceneObject::getObjectBox: a player's box stands on its feet;
        // ShapeBase::getControllingObject: 0 for an object nobody controls.
        script.ts()->execute("$box = LockShooter.getObjectBox(); $owner = LockShooter.getControllingObject();");
        assert(script.ts()->getGlobal("$box").toString() == "-0.6 -0.6 0 0.6 0.6 2.3");
        assert(script.ts()->getGlobal("$owner").toInt() == 0);
        script.ts()->execute("$worldBox = LockShooter.getWorldBox(); $worldCenter = LockShooter.getWorldBoxCenter();");
        float worldBox[6]{},worldCenter[3]{};
        assert(std::sscanf(script.ts()->getGlobal("$worldBox").toString().c_str(),"%f %f %f %f %f %f",
                           &worldBox[0],&worldBox[1],&worldBox[2],&worldBox[3],&worldBox[4],&worldBox[5])==6);
        assert(std::sscanf(script.ts()->getGlobal("$worldCenter").toString().c_str(),"%f %f %f",
                           &worldCenter[0],&worldCenter[1],&worldCenter[2])==3);
        for (int axis=0;axis<3;++axis)
            assert(std::fabs(worldCenter[axis]-(worldBox[axis]+worldBox[axis+3])*0.5f)<1e-4f);
        script.ts()->execute("LockShooter.setTransform(\"0 0 500 0 0 1 0.7853981634\");"
                              "$rotatedWorldBox = LockShooter.getWorldBox();");
        assert(std::sscanf(script.ts()->getGlobal("$rotatedWorldBox").toString().c_str(),
                           "%f %f %f %f %f %f",&worldBox[0],&worldBox[1],&worldBox[2],
                           &worldBox[3],&worldBox[4],&worldBox[5])==6);
        assert(std::fabs(worldBox[0]+0.848528f)<1e-3f&&std::fabs(worldBox[1]+0.848528f)<1e-3f&&
               std::fabs(worldBox[3]-0.848528f)<1e-3f&&std::fabs(worldBox[4]-0.848528f)<1e-3f&&
               worldBox[2]==500.0f&&std::fabs(worldBox[5]-502.3f)<1e-3f);
        shooter->transform=originalShooterTransform;
        for (const char* name : {"LockShooter", "LockHot", "HeatConnection"})
            ScriptEngine::instance().deleteScriptObject(name);
    }
    {
        // V12 Path::finishPath leaves out the final marker's duration.
        const size_t before = PathManager::paths().size();
        script.ts()->execute("new SimGroup(MissionGroup) { new Path(TestPath) {"
                             "  new Marker() { seqNum = 2; position = \"3 3 3\"; msToNext = 500; };"
                             "  new Marker(PathFirstMarker) { seqNum = 1; position = \"1 1 1\"; msToNext = 250; }; }; };"
                             "pathOnMissionLoadDone();");
        const auto& paths = PathManager::paths();
        assert(paths.size() == before + 1);
        const auto& path = paths.back();
        assert(path.positions.size() == 2 && path.positions[0].x == 1.0f && path.positions[1].x == 3.0f);
        assert(path.msToNext[0] == 250 && path.msToNext[1] == 500 && path.totalTime == 250);
        // V12 PathManagerEvent::pack reads the current state at send time,
        // including for events queued before a marker was edited.
        GameConnection pathConnection;
        pathConnection.curRate.packetSize = 4096;
        PathManager::transmitPaths(pathConnection);
        script.ts()->execute("PathFirstMarker.msToNext = 100; pathOnMissionLoadDone();");
        PathManager::transmitPaths(pathConnection);
        int revisions = 0;
        pathConnection.deliver = [&](const std::vector<uint8_t>& packet) {
            V12BitStream stream(packet.data(), packet.size());
            V12::DnetHeader header;
            assert(V12::readDnetHeader(stream, header));
            assert(!stream.readFlag() && !stream.readFlag()); // unchanged rates
            assert(stream.readU32() == 0); // move acknowledgement
            for (int i = 0; i < 6; ++i) assert(!stream.readFlag()); // no control object
            while (stream.readFlag()) { stream.readUnsigned(4); stream.readUnsigned(32); }
            assert(!stream.readFlag()); // no camera FOV update
            assert(!stream.readFlag()); // no unordered events
            while (stream.readFlag()) {
                if (!stream.readFlag()) stream.readUnsigned(7); // ordered sequence
                assert(stream.readUnsigned(6) == GameConnection::PathManagerEvent);
                assert(stream.readFlag()); // NewPaths
                const uint32_t count = stream.readU32();
                assert(count == before + 1);
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t total = stream.readU32();
                    const uint32_t points = stream.readU32();
                    if (i == before) {
                        assert(points == 2);
                        assert(total == 100u);
                    }
                    for (uint32_t j = 0; j < points; ++j) {
                        stream.readF32(); stream.readF32(); stream.readF32();
                        const uint32_t duration = stream.readU32();
                        if (i == before && j == 0)
                            assert(duration == 100u);
                    }
                }
                ++revisions;
            }
            assert(!stream.failed());
        };
        pathConnection.checkPacketSend(0.0);
        assert(revisions == 2);
        // Finished paths rebuild on Marker membership changes without another
        // pathOnMissionLoadDone, including deletion and group-to-group moves.
        script.ts()->execute("new Marker(AddedPathMarker) { seqNum = 3; position = \"5 5 5\"; msToNext = 400; };"
                             "TestPath.add(AddedPathMarker);");
        assert(PathManager::paths()[before].positions.size() == 3);
        assert(PathManager::paths()[before].totalTime == 600);
        script.ts()->execute("TestPath.remove(AddedPathMarker);");
        assert(PathManager::paths()[before].positions.size() == 2);
        assert(PathManager::paths()[before].totalTime == 100);
        script.ts()->execute("TestPath.add(AddedPathMarker); AddedPathMarker.delete();");
        assert(PathManager::paths()[before].positions.size() == 2);
        assert(PathManager::paths()[before].totalTime == 100);
        script.ts()->execute("new Path(OtherTestPath); MissionGroup.add(OtherTestPath); pathOnMissionLoadDone();"
                             "OtherTestPath.add(PathFirstMarker);");
        assert(PathManager::paths().size() == before + 2);
        assert(PathManager::paths()[before].positions.size() == 1);
        assert(PathManager::paths()[before].positions[0].x == 3.0f);
        assert(PathManager::paths()[before].totalTime == 0);
        assert(PathManager::paths()[before + 1].positions.size() == 1);
        assert(PathManager::paths()[before + 1].positions[0].x == 1.0f);
        assert(PathManager::paths()[before + 1].totalTime == 0);
    }
    {
        // math/mathTypes.cc: AngAxisF matrices as the engine builds them.
        script.ts()->execute("$mulV = MatrixMulVector(\"0 0 0 0 0 1 1.5707963\", \"1 0 0\");"
                             "$mulP = MatrixMulPoint(\"1 2 3 0 0 1 0\", \"1 1 1\");"
                             "$create = MatrixCreate(\"1 2 3\", \"0 0 1 180\");");
        float x = 9, y = 9, z = 9;
        std::sscanf(script.ts()->getGlobal("$mulV").toString().c_str(), "%f %f %f", &x, &y, &z);
        assert(std::abs(x) < 1e-5f && std::abs(y + 1.0f) < 1e-5f && std::abs(z) < 1e-5f);
        assert(script.ts()->getGlobal("$mulP").toString() == "2 3 4");
        assert(script.ts()->getGlobal("$create").toString() == "1 2 3 0 0 1 3.14159");
    }
    {
        // A controlled Player: its packet data (Player::writePacketData)
        // decodes as the control player with the server's position, and
        // moves run Player::processTick.
        script.ts()->execute("datablock PlayerData(LinkArmor) { maxForwardSpeed = 14; runForce = 4200; mass = 90; "
                             "  maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                             "new GameConnection(PlayerLinkClient);"
                             "new Player(PlayerLinkPlayer) { dataBlock = LinkArmor; };"
                             "PlayerLinkPlayer.setTransform(\"5 6 400 0 0 1 0\");");
        auto* server = EngineObjects::get<GameConnection>("PlayerLinkClient");
        auto* player = EngineObjects::get<PlayerObject>("PlayerLinkPlayer");
        assert(server && player);
        assert(std::abs(player->transform[11] - 400.0f) < 1e-4f);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        GameState last{};
        bool sawPlayer = false;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
            if (pd.gameState.controlPlayer.hasPosition) { last = pd.gameState; sawPlayer = true; }
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 500.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("PlayerLinkClient.setControlObject(PlayerLinkPlayer);");
        for (int tick = 0; tick < 20; ++tick) {
            client.pushMove(ClientMoveIn{});
            client.checkPacketSend(now);
            SimState::advanceServer(now);
            server->checkPacketSend(now + 0.01);
            now += 0.032;
        }
        // The whole control state again after ControlStateSkipAmount packets.
        for (int i = 0; i < GameConnection::ControlStateSkipAmount + 4; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        const int ghostIndex = server->ghostIndex(ScriptEngine::instance().objectKey(
            ScriptEngine::instance().findObject("PlayerLinkPlayer")));
        assert(ghostIndex >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->className == "Player");
        // Falling under gravity: the client's control data is the server's.
        assert(player->transform[11] < 400.0f);
        assert(sawPlayer);
        assert(std::abs(last.controlPlayer.position.x - 5.0f) < 1e-4f);
        assert(std::abs(last.controlPlayer.position.z - player->transform[11]) < 1e-3f);
    }
    {
        // Mounted images (shapeImage.cc): a ShapeBaseImageData state machine
        // on a controlled Player. The fire trigger of a move drives image
        // slot 0 (Player::updateMove); entering the fire state bumps the
        // networked fireCount and runs the state's script on the image
        // datablock; the client decodes the image in the ghost's ImageMask.
        script.ts()->execute(
            "datablock PlayerData(ImageArmor) { maxForwardSpeed = 14; runForce = 4200; mass = 90; "
            "  maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
            // The source interpreter's datablock body takes no array fields
            // (parseDatablock); the states are set as fields afterwards.
            "datablock ShapeBaseImageData(LinkTestImage) { offset = \"0 0.5 0\"; };"
            "LinkTestImage.stateName[0] = \"Activate\"; LinkTestImage.stateTimeoutValue[0] = 0.2;"
            "LinkTestImage.stateTransitionOnTimeout[0] = \"Ready\"; LinkTestImage.stateAllowImageChange[0] = false;"
            "LinkTestImage.stateName[1] = \"Ready\"; LinkTestImage.stateTransitionOnTriggerDown[1] = \"Fire\";"
            "LinkTestImage.stateName[2] = \"Fire\"; LinkTestImage.stateFire[2] = true; LinkTestImage.stateScript[2] = \"onFire\";"
            "LinkTestImage.stateTimeoutValue[2] = 0.1; LinkTestImage.stateTransitionOnTimeout[2] = \"Reload\";"
            "LinkTestImage.stateName[3] = \"Reload\"; LinkTestImage.stateTimeoutValue[3] = 0.1;"
            "LinkTestImage.stateTransitionOnTimeout[3] = \"Ready\";"
            "datablock ShapeBaseImageData(LinkOtherImage) { }; LinkOtherImage.stateName[0] = \"Idle\";"
            "function LinkTestImage::onMount(%data, %obj, %slot) { $imgMounted = %slot; $imgMountObj = %obj; }"
            "function LinkTestImage::onUnmount(%data, %obj, %slot) { $imgUnmounted++; }"
            "function LinkTestImage::onFire(%data, %obj, %slot) { $imgFired++; $imgFireSlot = %slot; $imgFireObj = %obj; }"
            "new GameConnection(ImageLinkClient);"
            "new Player(ImageLinkPlayer) { dataBlock = ImageArmor; };"
            "ImageLinkPlayer.setTransform(\"5 6 400 0 0 1 0\");"
            "$imgFired = 0; $imgUnmounted = 0;"
            "ImageLinkPlayer.mountImage(LinkTestImage, 0);"
            "$imgState0 = ImageLinkPlayer.getImageState(0);"
            "$imgMountedId = ImageLinkPlayer.getMountedImage(0);"
            "$imgSlot = ImageLinkPlayer.getMountSlot(LinkTestImage);"
            "$imgIsMounted = ImageLinkPlayer.isImageMounted(LinkTestImage);"
            "$imgLoaded = ImageLinkPlayer.getImageLoaded(0);"
            // Activate disallows image changes: the other image waits.
            "ImageLinkPlayer.mountImage(LinkOtherImage, 0);"
            "$imgPending = ImageLinkPlayer.getPendingImage(0);"
            "ImageLinkPlayer.mountImage(LinkTestImage, 0);"
            "$imgPendingAfter = ImageLinkPlayer.getPendingImage(0);"
            "$imgMuzzlePoint = ImageLinkPlayer.getMuzzlePoint(0);"
            "$imgMuzzleVector = ImageLinkPlayer.getMuzzleVector(0);");
        auto* server = EngineObjects::get<GameConnection>("ImageLinkClient");
        auto* player = EngineObjects::get<PlayerObject>("ImageLinkPlayer");
        assert(server && player);
        ScriptObject* playerObject = ScriptEngine::instance().findObject("ImageLinkPlayer");
        const int playerId = ScriptEngine::instance().objectId(playerObject);
        const int imageId = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("LinkTestImage"));
        const int otherId = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("LinkOtherImage"));
        assert(imageId >= 3 && imageId <= 2050);
        assert(script.ts()->getGlobal("$imgMounted").toInt() == 0);
        assert(script.ts()->getGlobal("$imgMountObj").toInt() == playerId);
        assert(script.ts()->getGlobal("$imgState0").toString() == "Activate");
        assert(script.ts()->getGlobal("$imgMountedId").toInt() == imageId);
        assert(script.ts()->getGlobal("$imgSlot").toInt() == 0);
        assert(script.ts()->getGlobal("$imgIsMounted").toInt() == 1);
        assert(script.ts()->getGlobal("$imgLoaded").toInt() == 1); // loaded defaults to true
        assert(script.ts()->getGlobal("$imgPending").toInt() == otherId);
        assert(script.ts()->getGlobal("$imgPendingAfter").toInt() == 0);
        assert(player->getMountedImage(0) && player->getMountedImage(0)->id == imageId);
        // Muzzle: the image offset from the eye-height mount at yaw 0.
        float mx = 0, my = 0, mz = 0;
        std::sscanf(script.ts()->getGlobal("$imgMuzzlePoint").toString().c_str(), "%f %f %f", &mx, &my, &mz);
        assert(std::abs(mx - 5.0f) < 1e-3f && std::abs(my - 6.5f) < 1e-3f && mz > 401.0f && mz < 403.0f);
        assert(script.ts()->getGlobal("$imgMuzzleVector").toString() == "0 1 0");

        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 700.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("ImageLinkClient.setControlObject(ImageLinkPlayer);");
        auto tick = [&](const ClientMoveIn& move) {
            client.pushMove(move);
            client.checkPacketSend(now);
            SimState::advanceServer(now);
            server->checkPacketSend(now + 0.01);
            now += 0.032;
        };
        // Activate times out (0.2 s) into Ready; the ghost goes out with
        // the image mounted (initial update).
        for (int i = 0; i < 15; ++i) tick(ClientMoveIn{});
        assert(std::string(player->getImageState(0)) == "Ready");
        assert(player->images[0].fireCount == 0);
        assert(script.ts()->getGlobal("$imgFired").toInt() == 0);
        const int ghostIndex = server->ghostIndex(ScriptEngine::instance().objectKey(playerObject));
        assert(ghostIndex >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->mountedImages[0].datablockId == imageId - 3);
        assert(ghost->mountedImages[0].fireCount == 0);
        const int linkSoundId = ScriptEngine::instance().objectId(
            ScriptEngine::instance().findObject("LinkSound")) - (int)DataBlockPack::ObjectIdFirst;
        script.ts()->execute("$soundStarted = ImageLinkPlayer.playAudio(0, LinkSound);");
        assert(script.ts()->getGlobal("$soundStarted").toInt() == 1);
        for (int i = 0; i < 3; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->soundThreads[0].valid && ghost->soundThreads[0].playing);
        assert(ghost->soundThreads[0].profileId == linkSoundId);
        script.ts()->execute("$soundStopped = ImageLinkPlayer.stopAudio(0);");
        assert(script.ts()->getGlobal("$soundStopped").toInt() == 1);
        for (int i = 0; i < 3; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->soundThreads[0].valid && !ghost->soundThreads[0].playing);
        // One tick of the fire trigger: Ready -> Fire.
        ClientMoveIn fire;
        fire.trigger[0] = true;
        tick(fire);
        assert(script.ts()->getGlobal("$imgFired").toInt() == 1);
        assert(script.ts()->getGlobal("$imgFireSlot").toInt() == 0);
        assert(script.ts()->getGlobal("$imgFireObj").toInt() == playerId);
        assert(player->images[0].fireCount == 1);
        assert(player->isImageFiring(0));
        // Released: Fire -> Reload -> Ready, no second shot.
        for (int i = 0; i < 15; ++i) tick(ClientMoveIn{});
        for (int i = 0; i < 20; ++i, now += 0.1) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.05);
        }
        assert(std::string(player->getImageState(0)) == "Ready");
        assert(script.ts()->getGlobal("$imgFired").toInt() == 1);
        assert(parser.getParseFault().empty());
        ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->className == "Player");
        assert(ghost->mountedImages[0].datablockId == imageId - 3);
        assert(ghost->mountedImages[0].fireCount == 1);
        assert(ghost->mountedImages[0].loaded && !ghost->mountedImages[0].triggerDown);
        // Unmounting runs onUnmount and empties the slot on the client too.
        script.ts()->execute("ImageLinkPlayer.unmountImage(0); $imgAfterUnmount = ImageLinkPlayer.getMountedImage(0);");
        assert(script.ts()->getGlobal("$imgUnmounted").toInt() == 1);
        assert(script.ts()->getGlobal("$imgAfterUnmount").toInt() == 0);
        for (int i = 0; i < 10; ++i, now += 0.1) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.05);
        }
        assert(parser.getParseFault().empty());
        ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->mountedImages[0].datablockId == -1);
    }
    {
        // Projectiles (projectile.cc, linearProjectile.cc and the retail
        // proj*.cc): created from script with retail-like datablocks, they
        // tick on the server against a ground plane and a Player, run the
        // datablock's onCollision / onExplode (RadiusExplosion's container
        // search), and ghost in the layout the client's readers decode,
        // explosions included.
        auto savedTriangles = serverCollision().triangles;
        auto savedWater = serverCollision().water;
        // No water here (an earlier block left a lava WaterBlock at 0 0 50).
        serverCollision().water = [](float, float) { return std::numeric_limits<float>::quiet_NaN(); };
        serverCollision().triangles = [](const Point3F&, const Point3F&, std::vector<PlayerPrediction::Triangle>& out) {
            out.push_back({{-1000, -1000, 0}, {1000, -1000, 0}, {1000, 1000, 0}, {0, 0, 1}});
            out.push_back({{-1000, -1000, 0}, {1000, 1000, 0}, {-1000, 1000, 0}, {0, 0, 1}});
        };
        // The same flat ground as terrain for the container's rays.
        auto savedGeometry = serverCollision().geometry;
        serverCollision().geometry = [](const Point3F& lo, const Point3F& hi, bool terrain, bool,
                                        std::vector<PlayerPrediction::Triangle>& out,
                                        std::vector<const ScriptObject*>* owners) {
            if (!terrain) return;
            serverCollision().triangles(lo, hi, out);
            if (owners) owners->resize(out.size(), nullptr);
        };
        script.ts()->execute(
            "datablock PlayerData(ProjArmor) { maxForwardSpeed = 14; runForce = 4200; mass = 90; maxEnergy = 60; "
            "  boxSize = \"1.2 1.2 2.3\"; maxDamage = 1.0; };"
            "datablock LinearProjectileData(ProjDisc) { directDamage = 0.5; hasDamageRadius = true; indirectDamage = 0.5; "
            "  damageRadius = 7.5; kickBackStrength = 1750; dryVelocity = 90; wetVelocity = 50; velInheritFactor = 0.5; "
            "  fizzleTimeMS = 5000; lifetimeMS = 5000; explodeOnDeath = true; };"
            "datablock TracerProjectileData(ProjTracer) { directDamage = 0.1; dryVelocity = 425; wetVelocity = 100; "
            "  fizzleTimeMS = 3000; lifetimeMS = 3000; tracerLength = 15; tracerWidth = 0.1; };"
            "datablock GrenadeProjectileData(ProjGrenade) { hasDamageRadius = true; indirectDamage = 0.4; damageRadius = 15; "
            "  grenadeElasticity = 0.3; grenadeFriction = 0.2; armingDelayMS = 250; muzzleVelocity = 40; gravityMod = 1.9; };"
            "datablock EnergyProjectileData(ProjBolt) { directDamage = 0.15; grenadeElasticity = 0.998; grenadeFriction = 0; "
            "  armingDelayMS = 500; muzzleVelocity = 90; drag = 0.05; gravityMod = 0; };"
            "datablock BombProjectileData(ProjBomb) { hasDamageRadius = true; indirectDamage = 1.1; damageRadius = 30; "
            "  grenadeElasticity = 0.25; grenadeFriction = 0.4; armingDelayMS = 2000; muzzleVelocity = 0.1; drag = 0.3; };"
            "datablock FlareProjectileData(ProjFlare) { grenadeElasticity = 0.35; grenadeFriction = 0.2; armingDelayMS = 6000; "
            "  muzzleVelocity = 15; drag = 0.1; gravityMod = 0.15; };"
            "datablock SeekerProjectileData(ProjMissile) { hasDamageRadius = true; indirectDamage = 0.8; damageRadius = 8; "
            "  lifetimeMS = 6000; muzzleVelocity = 10; maxVelocity = 80; turningSpeed = 110; acceleration = 200; "
            "  proximityRadius = 3; flechetteDelayMs = 550; };"
            "datablock SniperProjectileData(ProjSniper) { directDamage = 0.4; maxRifleRange = 1000; fadeTime = 1.0; };"
            "datablock TargetProjectileData(ProjLaser) { maxRifleRange = 1000; };"
            "datablock ShockLanceProjectileData(ProjLance) { zapDuration = 1.0; boltLength = 16.0; };"
            "datablock ELFProjectileData(ProjElf) { beamRange = 75; };"
            "datablock RepairProjectileData(ProjRepair) { beamRange = 10; };"
            "function ProjectileData::onCollision(%data, %proj, %col, %mod, %pos, %normal) {"
            "  $projCollision = $projCollision @ %data.getName() SPC %col SPC %mod @ \";\"; }"
            "function ProjectileData::onExplode(%data, %proj, %pos, %mod) {"
            "  $projExplode = $projExplode @ %data.getName() @ \";\";"
            "  InitContainerRadiusSearch(%pos, %data.damageRadius, $TypeMasks::PlayerObjectType);"
            "  while ((%t = containerSearchNext()) != 0)"
            "    $projRadius = $projRadius @ %t SPC containerSearchCurrRadDamageDist() SPC"
            "      calcExplosionCoverage(%pos, %t, $TypeMasks::TerrainObjectType) @ \";\"; }"
            "function ProjElf::zapTarget(%data, %proj, %target, %targeter) { $projZap = %target SPC %targeter; }"
            "function ProjElf::unzapTarget(%data, %proj, %target, %targeter) { $projUnzap = %target; }"
            // A burst of twelve projectiles: OptionsDlg's T1/LAN preset
            // ghosts them all before they expire.
            "$pref::Net::PacketRateToClient = 32; $pref::Net::PacketSize = 450; $pref::Net::PacketRateToServer = 32;"
            "new GameConnection(ProjClient);"
            "new Camera(ProjCamera) { position = \"0 0 20\"; };"
            "new Player(ProjTarget) { dataBlock = ProjArmor; };"
            "ProjTarget.setTransform(\"0 40 0 0 0 1 0\");"
            "new Player(ProjShooter) { dataBlock = ProjArmor; };"
            "ProjShooter.setTransform(\"0 -5 0 0 0 1 0\");"
            "new Player(ProjZapper) { dataBlock = ProjArmor; };"
            "ProjZapper.setTransform(\"0 -5 5 0 0 1 0\");");
        auto* server = EngineObjects::get<GameConnection>("ProjClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        script.ts()->execute("$pref::Net::PacketRateToClient = \"\"; $pref::Net::PacketSize = \"\"; "
                             "$pref::Net::PacketRateToServer = \"\";");
        DemoParser parser;
        parser.consumeExplosions();
        int packets = 0;
        std::set<std::string> classes;
        std::vector<DemoParser::PendingExplosion> explosions;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
            for (auto& e : parser.consumeExplosions()) explosions.push_back(e);
            for (int i = 0; i < 1024; ++i)
                if (const GhostEntry* g = parser.getGhostTracker().getGhost(i))
                    if (g->className.find("Projectile") != std::string::npos) classes.insert(g->className);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 700.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("ProjCamera.scopeToClient(ProjClient); ProjClient.setControlObject(ProjCamera);");
        auto step = [&](int ticks) {
            for (int tick = 0; tick < ticks; ++tick) {
                SimState::advanceServer(now);
                server->checkPacketSend(now + 0.01);
                client.checkPacketSend(now + 0.02);
                now += 0.032;
            }
        };
        step(1);
        // (Torch's parser does not take `new (%class)()` yet, so each is spelled out.)
        auto fire = [&](const char* var, const char* cls, const char* data, const char* pos, const char* dir,
                        const char* shooter = "ProjShooter") {
            script.ts()->execute(std::string("$") + var + " = new " + cls + "() { dataBlock = " + data +
                                 "; initialPosition = \"" + pos + "\"; initialDirection = \"" + dir +
                                 "\"; sourceObject = " + shooter + "; sourceSlot = 0; vehicleObject = 0; };"
                                 "$" + var + ".scopeToClient(ProjClient);");
        };
        fire("projDisc", "LinearProjectile", "ProjDisc", "0 0 1", "0 1 0");
        fire("projGren", "GrenadeProjectile", "ProjGrenade", "0 0 5", "1 0 0");
        fire("projTracer", "TracerProjectile", "ProjTracer", "5 0 1", "0 0 -1");
        fire("projBolt", "EnergyProjectile", "ProjBolt", "-5 0 1", "0 -1 0");
        fire("projBomb", "BombProjectile", "ProjBomb", "10 10 8", "0 0 -1");
        fire("projFlare", "FlareProjectile", "ProjFlare", "-10 -10 3", "0 0 1");
        fire("projMissile", "SeekerProjectile", "ProjMissile", "0 0 3", "0 1 0");
        fire("projSniper", "SniperProjectile", "ProjSniper", "0 0 1", "0 1 0");
        fire("projLaser", "TargetProjectile", "ProjLaser", "0 0 1", "0 1 0");
        const std::string laserKey=script.ts()->getGlobal("$projLaser").toString();
        auto* laser=EngineObjects::get<TargetProjectileObject>(laserKey);
        assert(laser);
        laser->truncated=true;
        laser->endPoint={1.25f,-2.5f,3.75f};
        laser->hitKey="ProjTarget";
        VMValue targetPoint;
        assert(script.ts()->callObjectMethod(laserKey,"getTargetPoint",{},&targetPoint));
        assert(targetPoint.toString()=="1.250000 -2.500000 3.750000 " +
               std::to_string(ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("ProjTarget"))));
        laser->truncated=false;
        assert(script.ts()->callObjectMethod(laserKey,"getTargetPoint",{},&targetPoint));
        assert(targetPoint.toString()=="0 0 0 -1");
        fire("projLance", "ShockLanceProjectile", "ProjLance", "0 38 1", "0 1 0");
        // The ELF's source is in the air when it fires (no image is mounted, so
        // the muzzle is the shape's origin).
        fire("projElf", "ELFProjectile", "ProjElf", "0 0 1", "0 1 0", "ProjZapper");
        const std::string elfKey=script.ts()->getGlobal("$projElf").toString();
        auto* elf=EngineObjects::get<ELFProjectileObject>(elfKey);
        auto* elfScript=ScriptEngine::instance().findObject(elfKey.c_str());
        assert(elf&&elfScript&&!elf->targetKey.empty());
        const auto& projectileNatives=script.ts()->getNatives();
        auto hasElfTarget=projectileNatives.find("elfprojectile::hastarget");
        assert(hasElfTarget!=projectileNatives.end());
        assert(hasElfTarget->second({VMValue(elfKey)}).toInt()==1);
        const std::string elfTarget=elf->targetKey;
        elf->targetKey="NoSuchTarget";
        assert(hasElfTarget->second({VMValue(elfKey)}).toInt()==0);
        elf->targetKey=elfTarget;
        script.ts()->execute(
            "$projMissileUntargeted = $projMissile.getTargetObject();"
            "$projMissile.setObjectTarget(ProjTarget);"
            "$projMissileTarget = $projMissile.getTargetObject();"
            "$projSniper.setEnergyPercentage(0.5);"
            "$projRepair = new RepairProjectile() { dataBlock = ProjRepair; initialPosition = \"0 0 1\"; "
            "  initialDirection = \"0 1 0\"; sourceObject = ProjShooter; sourceSlot = 0; targetObject = ProjTarget; };"
            "$projRepair.scopeToClient(ProjClient);");
        // The sniper hit the target in onAdd.
        const int targetId = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("ProjTarget"));
        assert(script.ts()->getGlobal("$projMissileUntargeted").toInt()==-1);
        assert(script.ts()->getGlobal("$projCollision").toString().find("ProjSniper " + std::to_string(targetId)) !=
               std::string::npos);
        assert(script.ts()->getGlobal("$projMissileTarget").toInt() == targetId);
        const std::string discKey = script.ts()->getGlobal("$projDisc").toString();
        auto* disc = EngineObjects::get<LinearProjectileObject>(discKey);
        assert(disc && !disc->segments[0].cutShort && disc->numSegments == 1);
        step(60);
        assert(parser.getParseFault().empty());
        // The disc struck the Player (a dynamic hit: the explosion update).
        const std::string collisions = script.ts()->getGlobal("$projCollision").toString();
        assert(collisions.find("ProjDisc " + std::to_string(targetId) + " 1") != std::string::npos);
        const std::string exploded = script.ts()->getGlobal("$projExplode").toString();
        assert(exploded.find("ProjDisc;") != std::string::npos);
        assert(exploded.find("ProjGrenade;") != std::string::npos);
        assert(exploded.find("ProjTracer;") != std::string::npos);
        assert(exploded.find("ProjBomb;") != std::string::npos);
        assert(exploded.find("ProjBolt") == std::string::npos); // unarmed bolt: mirrored off the ground
        // RadiusExplosion's search found the target, in the open.
        const std::string radius = script.ts()->getGlobal("$projRadius").toString();
        assert(radius.find(std::to_string(targetId) + " ") != std::string::npos);
        assert(radius.find(" 1;") != std::string::npos);
        // The ELF latched onto the Player in front of it.
        assert(script.ts()->getGlobal("$projZap").toString().find(std::to_string(targetId)) == 0);
        bool discExplosion = false, groundExplosion = false;
        for (const auto& e : explosions) {
            if (std::fabs(e.position.y - 39.4f) < 0.2f && std::fabs(e.position.z - 1.0f) < 0.1f) discExplosion = true;
            if (std::fabs(e.position.z) < 0.1f && e.normal.z > 0.99f) groundExplosion = true;
        }
        assert(discExplosion && groundExplosion);
        for (const char* cls : {"LinearProjectile", "TracerProjectile", "GrenadeProjectile", "EnergyProjectile",
                                "BombProjectile", "FlareProjectile", "SeekerProjectile", "SniperProjectile",
                                "TargetProjectile", "ShockLanceProjectile", "ELFProjectile", "RepairProjectile"})
            assert(classes.count(cls));
        // A spent grenade is deleted DeleteWaitTicks after it explodes; a
        // linear projectile stays hidden until its forecast end (+13 ticks).
        step(40);
        disc = EngineObjects::get<LinearProjectileObject>(discKey);
        assert(disc && disc->hidden);
        assert(!ScriptEngine::instance().findObject(script.ts()->getGlobal("$projGren").toString().c_str()));
        assert(parser.getParseFault().empty());
        // (the delete() native reaches for the client World, absent here)
        for (const char* var : {"$projElf", "$projLaser", "$projRepair", "$projFlare"})
            ScriptEngine::instance().deleteScriptObject(script.ts()->getGlobal(var).toString());
        assert(script.ts()->getGlobal("$projUnzap").toInt() == targetId);
        serverCollision().triangles = savedTriangles;
        serverCollision().geometry = savedGeometry;
        serverCollision().water = savedWater;
    }
    {
        // Vehicles (vehicle.cc, hoverVehicle.cc, flyingVehicle.cc): the
        // Rigid body over a ground plane. A HoverVehicle settles on its
        // stabilizer springs, a FlyingVehicle holds its height on the
        // hovering jet, and the hover's ghost decodes in the client's reader.
        auto savedTriangles = serverCollision().triangles;
        auto savedWater = serverCollision().water;
        serverCollision().water = [](float, float) { return std::numeric_limits<float>::quiet_NaN(); };
        serverCollision().triangles = [](const Point3F&, const Point3F&, std::vector<PlayerPrediction::Triangle>& out) {
            out.push_back({{-1000, -1000, 0}, {1000, -1000, 0}, {1000, 1000, 0}, {0, 0, 1}});
            out.push_back({{-1000, -1000, 0}, {1000, 1000, 0}, {-1000, 1000, 0}, {0, 0, 1}});
        };
        // The same flat ground as terrain for the container's rays.
        auto savedGeometry = serverCollision().geometry;
        serverCollision().geometry = [](const Point3F& lo, const Point3F& hi, bool terrain, bool,
                                        std::vector<PlayerPrediction::Triangle>& out,
                                        std::vector<const ScriptObject*>* owners) {
            if (!terrain) return;
            serverCollision().triangles(lo, hi, out);
            if (owners) owners->resize(out.size(), nullptr);
        };
        script.ts()->execute(
            "datablock HoverVehicleData(TestHover) { mass = 400; dragForce = 25 / 45.0; mainThrustForce = 30; "
            "  strafeThrustForce = 20; stabLenMin = 2.25; stabLenMax = 3.75; stabSpringConstant = 30; "
            "  stabDampingConstant = 10; floatingGravMag = 3.5; integration = 2; maxEnergy = 150; };"
            "function TestHover::onCollision(%data,%obj,%collided,%forceVehicleNode) { $testVehicleCollisionTarget = %collided; $testForceVehicleNode = %forceVehicleNode; };"
            "function TestHover::onImpact(%data,%obj,%collObj,%vec,%speed) { $testVehicleImpactVector = %vec; $testVehicleImpactSpeed = %speed; };"
            "datablock FlyingVehicleData(TestFlyer) { mass = 150; maxAutoSpeed = 15; autoAngularForce = 400; "
            "  autoLinearForce = 300; hoverHeight = 5; jetForce = 3000; maxEnergy = 150; };"
            "new GameConnection(VehLinkClient);"
            "new HoverVehicle(TestHoverV) { dataBlock = TestHover; position = \"0 0 6\"; };"
            "new FlyingVehicle(TestFlyerV) { dataBlock = TestFlyer; position = \"30 0 12\"; };"
            "$hoverClass = TestHoverV.getDataBlock().className;");
        EngineObjects::registerClass("WheeledVehicle", [] { return std::make_shared<WheeledVehiclePhysicsProbe>(); });
        EngineObjects::registerClass("HoverVehicle", [] { return std::make_shared<HoverVehiclePhysicsProbe>(); });
        script.ts()->execute("datablock WheeledVehicleData(TestVehicleMassCenter) { mass = 400; "
                             "massCenter = \"1 2 3\"; };"
                             "new WheeledVehicle(TestVehicleMassCenterV) { dataBlock = TestVehicleMassCenter; };");
        auto* massCenterProbe=EngineObjects::get<WheeledVehiclePhysicsProbe>("TestVehicleMassCenterV");
        assert(massCenterProbe);
        const Point3F massCenter=massCenterProbe->massCenterForProbe();
        assert(massCenter.x==0.0f&&massCenter.y==0.0f&&massCenter.z==0.0f);
        ScriptEngine::instance().deleteScriptObject("TestVehicleMassCenterV");
        ScriptEngine::instance().deleteScriptObject("TestVehicleMassCenter");
        script.ts()->execute("datablock WheeledVehicleData(TestT2GyroDamping) { mass = 400; gyroDamping = 0.3; "
                             "antiRockForce = 0; drag = 0; };"
                             "new WheeledVehicle(TestT2GyroDampingV) { dataBlock = TestT2GyroDamping; position = \"5000 5000 5000\"; };");
        auto* gyroProbe=EngineObjects::get<WheeledVehiclePhysicsProbe>("TestT2GyroDampingV");
        assert(gyroProbe);
        gyroProbe->setAngularState({2,-3,4},{0,0,0});
        gyroProbe->updateForcesForProbe();
        const Point3F gyroTorque=gyroProbe->torqueForProbe();
        // The retail T2 WheeledVehicleData fields are serialized but this
        // updateForces implementation does not consume gyroDamping.
        assert(std::fabs(gyroTorque.x)<1e-5f&&
               std::fabs(gyroTorque.y)<1e-5f&&
               std::fabs(gyroTorque.z)<1e-5f);
        ScriptEngine::instance().deleteScriptObject("TestT2GyroDampingV");
        ScriptEngine::instance().deleteScriptObject("TestT2GyroDamping");
        script.ts()->execute("datablock WheeledVehicleData(TestT2GyroForce) { mass = 400; gyroForce = 400; "
                             "gyroDamping = 0; antiRockForce = 0; drag = 0; };"
                             "new WheeledVehicle(TestT2GyroForceV) { dataBlock = TestT2GyroForce; position = \"5000 5000 5000\"; };");
        auto* gyroForceProbe=EngineObjects::get<WheeledVehiclePhysicsProbe>("TestT2GyroForceV");
        assert(gyroForceProbe);
        const float tiltAngle=0.5f;
        const float c=std::cos(tiltAngle),s=std::sin(tiltAngle);
        gyroForceProbe->setRigidTransformForProbe({c,0,s,5000, 0,1,0,5000, -s,0,c,5000, 0,0,0,1});
        gyroForceProbe->updateForcesForProbe();
        const Point3F righting=gyroForceProbe->torqueForProbe();
        // gyroForce is likewise a packed datablock field with no T2 force
        // application in the retail WheeledVehicle update.
        assert(std::fabs(righting.x)<1e-5f&&std::fabs(righting.y)<1e-5f&&std::fabs(righting.z)<1e-5f);
        ScriptEngine::instance().deleteScriptObject("TestT2GyroForceV");
        ScriptEngine::instance().deleteScriptObject("TestT2GyroForce");
        script.ts()->execute("datablock HoverVehicleData(TestT2HoverGyroDrag) { mass = 400; gyroDrag = 0.5; drag = 0; "
                             "stabLenMin = 0; stabLenMax = 0; normalForce = 0; restorativeForce = 0; };"
                             "new HoverVehicle(TestT2HoverGyroDragV) { dataBlock = TestT2HoverGyroDrag; position = \"5000 5000 5000\"; };");
        auto* hoverGyroProbe=EngineObjects::get<HoverVehiclePhysicsProbe>("TestT2HoverGyroDragV");
        assert(hoverGyroProbe);
        hoverGyroProbe->setAngularState({2,-3,4},{10,20,30});
        hoverGyroProbe->updateForcesForProbe();
        const Point3F hoverGyroTorque=hoverGyroProbe->torqueForProbe();
        assert(std::fabs(hoverGyroTorque.x+5.0f)<1e-5f&&
               std::fabs(hoverGyroTorque.y+10.0f)<1e-5f&&
               std::fabs(hoverGyroTorque.z+15.0f)<1e-5f);
        ScriptEngine::instance().deleteScriptObject("TestT2HoverGyroDragV");
        ScriptEngine::instance().deleteScriptObject("TestT2HoverGyroDrag");
        script.ts()->execute("datablock HoverVehicleData(TestT2MinRoll) { mass = 400; minRollSpeed = 3; "
                             "gyroDrag = 0; steeringForce = 0; rollForce = 10; normalForce = 0; "
                             "restorativeForce = 0; stabLenMin = 0; stabLenMax = 0; };"
                             "new HoverVehicle(TestT2MinRollV) { dataBlock = TestT2MinRoll; position = \"5000 5000 5000\"; };");
        auto* rollProbe=EngineObjects::get<HoverVehiclePhysicsProbe>("TestT2MinRollV");
        assert(rollProbe);
        rollProbe->setRollControl(2.9f,1.0f);
        rollProbe->updateForcesForProbe();
        assert(std::fabs(rollProbe->torqueForProbe().y-10.0f)<1e-4f);
        rollProbe->setRollControl(3.0f,1.0f);
        rollProbe->updateForcesForProbe();
        assert(std::fabs(rollProbe->torqueForProbe().y-10.0f)<1e-4f);
        ScriptEngine::instance().deleteScriptObject("TestT2MinRollV");
        ScriptEngine::instance().deleteScriptObject("TestT2MinRoll");
        EngineObjects::registerClass("FlyingVehicle", [] { return std::make_shared<FlyingVehiclePhysicsProbe>(); });
        script.ts()->execute("datablock FlyingVehicleData(TestT2FlyingMinRoll) { mass = 150; minRollSpeed = 3; "
                             "maxSteeringAngle = 1; steeringRollForce = 10; steeringForce = 0; "
                             "autoAngularForce = 0; rollForce = 0; minDrag = 0; rotationalDrag = 0; drag = 0; "
                             "hoverHeight = 2; jetForce = 0; };"
                             "new FlyingVehicle(TestT2FlyingMinRollV) { dataBlock = TestT2FlyingMinRoll; "
                             "position = \"5000 5000 5000\"; };");
        auto* flyingRollProbe=EngineObjects::get<FlyingVehiclePhysicsProbe>("TestT2FlyingMinRollV");
        assert(flyingRollProbe);
        flyingRollProbe->setRollControl(2.9f,1.0f);
        flyingRollProbe->updateForcesForProbe();
        assert(std::fabs(flyingRollProbe->torqueForProbe().y-10.0f/150.0f)<1e-5f);
        flyingRollProbe->setRollControl(3.0f,1.0f);
        flyingRollProbe->updateForcesForProbe();
        assert(std::fabs(flyingRollProbe->torqueForProbe().y-10.0f/150.0f)<1e-5f);
        ScriptEngine::instance().deleteScriptObject("TestT2FlyingMinRollV");
        ScriptEngine::instance().deleteScriptObject("TestT2FlyingMinRoll");
        script.ts()->execute("datablock FlyingVehicleData(TestT2RotationalDrag) { mass = 150; maxAutoSpeed = 0; "
                             "autoAngularForce = 0; autoLinearForce = 0; hoverHeight = 2; jetForce = 0; "
                             "rotationalDrag = 0.5; drag = 0; minDrag = 0; steeringForce = 0; "
                             "steeringRollForce = 0; rollForce = 0; };"
                             "new FlyingVehicle(TestT2RotationalDragV) { dataBlock = TestT2RotationalDrag; "
                             "position = \"5000 5000 5000\"; };");
        auto* rotationalDragProbe=EngineObjects::get<FlyingVehiclePhysicsProbe>("TestT2RotationalDragV");
        assert(rotationalDragProbe);
        rotationalDragProbe->setAngularState({2,-3,4},{10,20,30});
        rotationalDragProbe->updateForcesForProbe();
        const Point3F rotationalDragTorque=rotationalDragProbe->torqueForProbe();
        assert(std::fabs(rotationalDragTorque.x+5.0f/150.0f)<1e-5f&&
               std::fabs(rotationalDragTorque.y+10.0f/150.0f)<1e-5f&&
               std::fabs(rotationalDragTorque.z+15.0f/150.0f)<1e-5f);
        ScriptEngine::instance().deleteScriptObject("TestT2RotationalDragV");
        ScriptEngine::instance().deleteScriptObject("TestT2RotationalDrag");
        // GameBaseData::onAdd: className defaults to the C++ class name.
        assert(script.ts()->getGlobal("$hoverClass").toString() == "HoverVehicleData");
        auto* hover = EngineObjects::get<HoverVehicleObject>("TestHoverV");
        auto* flyer = EngineObjects::get<FlyingVehicleObject>("TestFlyerV");
        assert(hover && flyer);
        for (int i = 0; i < 250; ++i) {
            hover->processMove(nullptr);
            flyer->processMove(nullptr);
        }
        // The hover's box floats above the ground, at rest.
        assert(hover->transform[11] > 0.05f && hover->transform[11] < 4.0f);
        assert(std::abs(hover->getVelocity().z) < 0.5f);
        assert(std::abs(flyer->transform[11] - 12.0f) < 1.0f);

        auto* server = EngineObjects::get<GameConnection>("VehLinkClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 900.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("TestHoverV.scopeToClient(VehLinkClient); TestFlyerV.scopeToClient(VehLinkClient);");
        for (int i = 0; i < 20; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        const int hoverGhost = server->ghostIndex(ScriptEngine::instance().objectKey(hover->script));
        const int flyerGhost = server->ghostIndex(ScriptEngine::instance().objectKey(flyer->script));
        assert(hoverGhost >= 0 && flyerGhost >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(hoverGhost);
        assert(ghost && ghost->className == "HoverVehicle");
        assert(std::abs(ghost->position.z - hover->transform[11]) < 0.05f);
        assert(parser.getGhostTracker().getGhost(flyerGhost)->className == "FlyingVehicle");
        {
            // Vehicle::advanceToCollision: a player in the hover's way is
            // pushed along (Player::displaceObject), not run into.
            script.ts()->execute("datablock PlayerData(PushArmor) { mass = 90; maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                                 "function PushArmor::onCollision(%data,%obj,%col,%forceVehicleNode) { $genericForceVehicleNode = %forceVehicleNode; };"
                                 "new Player(PushPlayer) { dataBlock = PushArmor; };");
            auto* pushed = EngineObjects::get<PlayerObject>("PushPlayer");
            assert(pushed);
            const float startX = hover->transform[3] + 2.0f;
            pushed->setTransform({1, 0, 0, startX, 0, 1, 0, hover->transform[7], 0, 0, 1, 0, 0, 0, 0, 1});
            for (int i = 0; i < 10; ++i) pushed->processMove(nullptr);
            const float groundX = pushed->transform[3];
            script.ts()->setGlobal("$testVehicleCollisionTarget",VMValue(""));
            script.ts()->setGlobal("$testForceVehicleNode",VMValue("unset"));
            const float velocityBeforeImpulse=hover->getVelocity().x;
            hover->applyImpulse({hover->transform[3], hover->transform[7], hover->transform[11]}, {15.0f, 0, 0});
            assert(std::abs(hover->getVelocity().x-velocityBeforeImpulse-15.0f)<0.1f);
            float maxX = groundX;
            for (int i = 0; i < 40; ++i) {
                hover->processMove(nullptr);
                pushed->processMove(nullptr);
                maxX = std::max(maxX, pushed->transform[3]);
            }
            assert(maxX > groundX + 1.0f);
            assert(!script.ts()->getGlobal("$testVehicleCollisionTarget").toString().empty());
            assert(script.ts()->getGlobal("$testForceVehicleNode").toString().empty());
            script.ts()->execute("new StaticShape(GenericCollisionTarget) {};");
            pushed->queueCollision("GenericCollisionTarget");
            pushed->notifyCollision();
            assert(script.ts()->getGlobal("$genericForceVehicleNode").toString().empty());
            ScriptEngine::instance().deleteScriptObject("GenericCollisionTarget");
            ScriptEngine::instance().deleteScriptObject("PushPlayer");
        }
        {
            // VehicleBlocker (a flag's): a box only vehicles collide with.
            float lo[3], hi[3];
            hover->worldBox(lo, hi);
            const float wall = hi[0] + 4.0f;
            char buffer[256];
            std::snprintf(buffer, sizeof(buffer),
                          "new VehicleBlocker(TestBlocker) { position = \"%g %g 0\"; dimensions = \"2 6 20\"; };",
                          wall + 2.0f, hover->transform[7]);
            script.ts()->execute(buffer);
            script.ts()->setGlobal("$testVehicleImpactVector",VMValue(""));
            script.ts()->setGlobal("$testVehicleImpactSpeed",VMValue(0));
            hover->applyImpulse({hover->transform[3], hover->transform[7], hover->transform[11]}, {40.0f, 0, 0});
            float maxFront = hi[0];
            for (int i = 0; i < 60; ++i) {
                hover->processMove(nullptr);
                hover->worldBox(lo, hi);
                maxFront = std::max(maxFront, hi[0]);
            }
            assert(maxFront < wall + 0.5f);
            float impactX=0,impactY=0,impactZ=0;
            assert(std::sscanf(script.ts()->getGlobal("$testVehicleImpactVector").toString().c_str(),
                               "%f %f %f",&impactX,&impactY,&impactZ)==3);
            assert(impactX>0.0f&&script.ts()->getGlobal("$testVehicleImpactSpeed").toFloat()>25.0f);
            ScriptEngine::instance().deleteScriptObject("TestBlocker");
        }
        for (const char* name : {"TestHoverV", "TestFlyerV"}) ScriptEngine::instance().deleteScriptObject(name);
        serverCollision().triangles = savedTriangles;
        serverCollision().geometry = savedGeometry;
        serverCollision().water = savedWater;
    }
    {
        // ProjectileData::calculateAim: a linear shot at a still target goes
        // straight at it; a grenade's arc lands on it (the quartic solver);
        // a sniper shot past maxRifleRange cannot be aimed.
        script.ts()->execute(
            "datablock LinearProjectileData(AimDisc) { dryVelocity = 90; velInheritFactor = 0.5; lifetimeMS = 5000; };"
            "datablock GrenadeProjectileData(AimGren) { muzzleVelocity = 47; velInheritFactor = 0.5; gravityMod = 1.0; "
            "  lifetimeMS = 5000; };"
            "datablock SniperProjectileData(AimSnipe) { maxRifleRange = 1000; };");
        Point3F vMin, vMax;
        float tMin, tMax;
        auto* disc = ScriptEngine::instance().findObject("AimDisc");
        assert(ProjectileAim::calculateAim(disc, {0, 90, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
        assert(std::abs(vMin.y - 1.0f) < 1e-4f && std::abs(tMin - 1.0f) < 1e-3f);
        auto* gren = ScriptEngine::instance().findObject("AimGren");
        assert(ProjectileAim::calculateAim(gren, {0, 60, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
        // Fired along vMin at 47 m/s under 9.81 m/s^2, it lands at (0, 60, 0).
        const float x = vMin.y * 47 * tMin, z = vMin.z * 47 * tMin - 0.5f * 9.81f * tMin * tMin;
        assert(std::abs(x - 60.0f) < 0.05f && std::abs(z) < 0.05f && vMin.z > 0);
        auto* snipe = ScriptEngine::instance().findObject("AimSnipe");
        assert(!ProjectileAim::calculateAim(snipe, {0, 1500, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
        assert(ProjectileAim::calculateAim(snipe, {0, 500, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
    }
    {
        // ForceFieldBare: closed, its box blocks every mover (and rays);
        // open() fades it over fadeMS and then it blocks only vehicles.
        script.ts()->execute(
            "datablock ForceFieldBareData(TestField) { fadeMS = 64; teamPermiable = true; };"
            "new ForceFieldBare(TestFieldF) { dataBlock = TestField; position = \"0 0 0\"; scale = \"4 0.25 4\"; };"
            "new Player(TestFieldP) { dataBlock = ProjArmor; };");
        auto* field = EngineObjects::get<ForceFieldBareObject>("TestFieldF");
        auto* walker = EngineObjects::get<PlayerObject>("TestFieldP");
        assert(field && walker && field->state == ForceFieldBareObject::Closed);
        {
            Point3F lo{}, hi{};
            field->worldBox(lo, hi);
            assert(std::fabs((lo.x + hi.x) * 0.5f - 2.0f) < 1e-5f);
            assert(std::fabs((lo.y + hi.y) * 0.5f - 0.125f) < 1e-5f);
            assert(std::fabs((lo.z + hi.z) * 0.5f - 2.0f) < 1e-5f);
        }
        std::vector<PlayerPrediction::Triangle> tris;
        ForceFields::gather(nullptr, {-1, -1, -1}, {1, 1, 1}, tris);
        assert(tris.size() == 12);
        // Same sensor group (no targets: 0) and teamPermiable: the player passes.
        tris.clear();
        ForceFields::gather(walker, {-1, -1, -1}, {1, 1, 1}, tris);
        assert(tris.empty());
        // PhysicalZone (forceField.cs puts one in every field): the
        // polyhedron's twelve outward triangles while active, none after
        // deactivate().
        script.ts()->execute("new PhysicalZone(TestFieldZone) { position = \"0 0 0\"; scale = \"4 0.25 4\";"
                             "  polyhedron = \"0 1 0 1 0 0 0 -1 0 0 0 100\"; velocityMod = 0.1;"
                             "  gravityMod = 0.5; appliedForce = \"1 2 3\"; rotation = \"0 0 1 90\"; };");
        {
            const float effectLo[3] = {-1, -1, -1}, effectHi[3] = {1, 1, 1};
            const auto effect = PhysicalZones::effects(effectLo, effectHi);
            assert(effect.gravityMod == 0.5f && std::fabs(effect.appliedForce.x - 2.0f) < 1e-5f &&
                   std::fabs(effect.appliedForce.y + 1.0f) < 1e-5f && effect.appliedForce.z == 3.0f);
            PhysicalZoneGrenadeProbe grenade;
            grenade.setGravityMod(1.0f);
            grenade.setPosition({0,0,0});
            grenade.velocity = {0,0,0};
            Point3F grenadeNext{};
            grenade.advance(grenadeNext);
            assert(std::fabs(grenade.velocity.x - 2.0f * 0.032f) < 1e-5f);
            assert(std::fabs(grenade.velocity.y + 1.0f * 0.032f) < 1e-5f);
            const float expectedGravity = SimState::server().gravity * 0.5f * 0.4905f + 3.0f;
            assert(std::fabs(grenade.velocity.z - expectedGravity * 0.032f) < 1e-5f);
            std::vector<PlayerPrediction::Zone> zones;
            PhysicalZones::gather({-1, -1, -1}, {1, 1, 1}, zones);
            assert(zones.size() == 1 && zones[0].triangles.size() == 12 && zones[0].velocityMod == 0.1f);
            for (const auto& t : zones[0].triangles) {
                const Point3F c{0.125f, -2.0f, 200.0f};
                assert(PlayerPrediction::dot(t.n, PlayerPrediction::sub(t.a, c)) > 0);
            }
            script.ts()->execute("TestFieldZone.deactivate();");
            const auto inactiveEffect = PhysicalZones::effects(effectLo, effectHi);
            assert(inactiveEffect.gravityMod == 1.0f && inactiveEffect.appliedForce.x == 0.0f);
            zones.clear();
            PhysicalZones::gather({-1, -1, -1}, {1, 1, 1}, zones);
            assert(zones.empty());
            script.ts()->execute("TestFieldZone.activate();");
            PhysicalZones::gather({-1, -1, -1}, {1, 1, 1}, zones);
            assert(zones.size() == 1);
            ScriptEngine::instance().deleteScriptObject("TestFieldZone");
        }
        // ShapeBase::isInForceField: the closed field reaching into the
        // player's box; none once the player stands clear.
        walker->setTransform({1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
        script.ts()->execute("$inField = TestFieldP.isInForceField(); $fieldId = TestFieldF.getId();"
                             "TestFieldP.setTransform(\"1 20 0 0 0 1 0\"); $outField = TestFieldP.isInForceField();"
                             "$mod = mMod(-7, 3) SPC mMod(7.9, 3);");
        assert(script.ts()->getGlobal("$inField").toInt() == script.ts()->getGlobal("$fieldId").toInt());
        assert(script.ts()->getGlobal("$outField").toInt() == 0);
        assert(script.ts()->getGlobal("$mod").toString() == "-1 1");
        script.ts()->execute("TestFieldF.open();");
        assert(field->state == ForceFieldBareObject::Opening);
        for (int i = 0; i < 3; ++i) field->processMove(nullptr);
        assert(field->isOpen());
        tris.clear();
        ForceFields::gather(nullptr, {-1, -1, -1}, {1, 1, 1}, tris);
        assert(tris.empty());
        script.ts()->execute("TestFieldF.close();");
        assert(field->state == ForceFieldBareObject::Closing);
        for (int i = 0; i < 3; ++i) field->processMove(nullptr);
        assert(field->state == ForceFieldBareObject::Closed);
        for (const char* name : {"TestFieldF", "TestFieldP"}) ScriptEngine::instance().deleteScriptObject(name);
    }
    {
        // Corrected aim stops at dynamic server-container objects as well as
        // terrain/interior geometry.
        TorqueScript* ts = script.ts();
        ts->execute("new ShapeBase(AimBlockerProbe) { position = \"0 100 1000\"; };");
        assert(EngineObjects::get<ShapeBase>("AimBlockerProbe"));
        CorrectedAimProbe source;
        source.transform[11] = 1000.0f;
        std::array<float,16> muzzle{1,0,0,10, 0,1,0,0, 0,0,1,1000, 0,0,0,1};
        float aim[3]{};
        assert(source.getCorrectedAim(muzzle,aim));
        assert(aim[0] < -0.05f && aim[1] > 0.99f);
        assert(ScriptEngine::instance().deleteScriptObject("AimBlockerProbe"));
    }
    {
        script.ts()->execute("new ShapeBase(MountParentProbe) { position = \"4 5 6\"; };"
                              "new ShapeBase(MountChildProbe) { position = \"0 0 0\"; };");
        auto* parent = EngineObjects::get<ShapeBase>("MountParentProbe");
        auto* child = EngineObjects::get<ShapeBase>("MountChildProbe");
        assert(parent && child);
        parent->mountObject(*child,3);
        assert(child->mount == parent->handle() && parent->mounted.size() == 1);
        child->followMount();
        assert(child->transform[3] == parent->transform[3] && child->transform[7] == parent->transform[7] &&
               child->transform[11] == parent->transform[11]);
        child->unmount();
        assert(child->mount.empty() && parent->mounted.empty());
        assert(ScriptEngine::instance().deleteScriptObject("MountChildProbe"));
        assert(ScriptEngine::instance().deleteScriptObject("MountParentProbe"));

        script.ts()->execute("datablock ShapeBaseImageData(EyeOffsetProbe) { eyeOffset = \"1 2 3\";"
                              " eyeRotation = \"0 0 1 90\"; correctMuzzleVector = false; mass = 3; };");
        const auto eyeOffsetImage=ShapeBaseImageData::find("EyeOffsetProbe");
        assert(eyeOffsetImage&&eyeOffsetImage->useEyeOffset&&!eyeOffsetImage->correctMuzzleVector);
        ShapeBase imageOwner;
        imageOwner.readFields();
        imageOwner.transform[3]=10; imageOwner.transform[7]=20; imageOwner.transform[11]=30;
        assert(imageOwner.effectiveMass==1.0f);
        assert(imageOwner.mountImage(eyeOffsetImage,0,false,0));
        assert(imageOwner.effectiveMass==4.0f);
        const auto eyeOffsetTransform=imageOwner.getImageTransform(0);
        assert(eyeOffsetTransform[3]==11&&eyeOffsetTransform[7]==22&&eyeOffsetTransform[11]==33);
        assert(imageOwner.unmountImage(0) && imageOwner.effectiveMass==1.0f);
        assert(ScriptEngine::instance().deleteScriptObject("EyeOffsetProbe"));
    }
    {
        // Convex-feature edge/edge contact: the triangle crosses a box edge
        // between vertices, so vertex-only plane tests cannot see it.
        HoverCollisionMaskProbe hoverMask;
        FlyingCollisionMaskProbe flyingMask;
        WheeledCollisionMaskProbe wheeledMask;
        assert(!(hoverMask.mask()&SimContainer::WaterObjectType));
        assert(flyingMask.mask()&SimContainer::WaterObjectType);
        assert(!(wheeledMask.mask()&SimContainer::WaterObjectType));
        for (uint32_t mask:{hoverMask.mask(),flyingMask.mask(),wheeledMask.mask()}) {
            assert(mask&SimContainer::TerrainObjectType);
            assert(mask&SimContainer::ForceFieldObjectType);
        }
        Rigid centeredRigid;
        centeredRigid.mass=2.0f;
        centeredRigid.oneOverMass=0.5f;
        centeredRigid.centerOfMass={1,0,0};
        centeredRigid.state.setTransform({1,0,0,10, 0,1,0,0, 0,0,1,0, 0,0,0,1});
        centeredRigid.setObjectInertia();
        assert(std::fabs(centeredRigid.invObjectInertia[0]-1.0f)<1e-5f);
        const Point3F centerOffset=centeredRigid.offsetFromCenterOfMass(centeredRigid.state,{11,0,0});
        assert(centerOffset.x==0.0f&&centerOffset.y==0.0f&&centerOffset.z==0.0f);
        centeredRigid.applyImpulse(centeredRigid.state,centerOffset,{0,2,0});
        assert(std::fabs(centeredRigid.state.linVelocity.y-1.0f)<1e-5f);
        assert(centeredRigid.state.angMomentum.x==0.0f&&centeredRigid.state.angMomentum.y==0.0f&&
               centeredRigid.state.angMomentum.z==0.0f);
        Rigid rotatingRigid;
        rotatingRigid.centerOfMass={1,0,0};
        rotatingRigid.state.setTransform({1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1});
        rotatingRigid.state.angVelocity={0,0,1};
        const Point3F centerBefore=rotatingRigid.worldCenterOfMass(rotatingRigid.state);
        rotatingRigid.integrate(rotatingRigid.state,(float)M_PI*0.5f);
        const Point3F centerAfter=rotatingRigid.worldCenterOfMass(rotatingRigid.state);
        assert(std::fabs(centerBefore.x-centerAfter.x)<1e-4f&&
               std::fabs(centerBefore.y-centerAfter.y)<1e-4f&&
               std::fabs(centerBefore.z-centerAfter.z)<1e-4f);
        assert(std::fabs(rotatingRigid.state.linPosition.x)>0.5f||
               std::fabs(rotatingRigid.state.linPosition.y)>0.5f);
        Rigid boxRigid;
        boxRigid.mass=12.0f;
        boxRigid.setObjectInertia({2,4,6});
        assert(std::fabs(boxRigid.invObjectInertia[0]-1.0f)<1e-5f);
        assert(std::fabs(boxRigid.invObjectInertia[5]-1.0f)<1e-5f);
        assert(std::fabs(boxRigid.invObjectInertia[10]-1.0f)<1e-5f);
        Rigid t2WheeledRigid;
        t2WheeledRigid.mass=2000.0f;
        t2WheeledRigid.setObjectInertia();
        assert(t2WheeledRigid.invObjectInertia[0]==1.0f&&
               t2WheeledRigid.invObjectInertia[5]==1.0f&&
               t2WheeledRigid.invObjectInertia[10]==1.0f);
        Rigid trialRigid;
        Rigid::State trial=trialRigid.state;
        trial.angVelocity={0,0,1};
        trialRigid.integrate(trial,0.1f);
        assert(std::fabs(trial.angPosition.z)<1e-6f);
        trialRigid.state.angVelocity={0,0,1};
        trial=trialRigid.state;
        trial.angVelocity={0,1,0};
        trialRigid.integrate(trial,0.1f);
        assert(std::fabs(trial.angPosition.y)>1e-3f&&std::fabs(trial.angPosition.z)<1e-6f);
        Rigid impactRigid;
        impactRigid.mass=2.0f;
        impactRigid.oneOverMass=0.5f;
        impactRigid.restitution=0.0f;
        impactRigid.friction=0.25f;
        impactRigid.state.linVelocity={-2,1,0};
        impactRigid.state.linMomentum={-4,2,0};
        assert(impactRigid.resolveCollision(impactRigid.state,{0,0,0},{1,0,0}));
        assert(std::fabs(impactRigid.state.linVelocity.x)<1e-5f);
        assert(std::fabs(impactRigid.state.linVelocity.y)<1e-5f);
        auto& world = serverCollision();
        const auto oldTriangles = world.triangles;
        std::vector<PlayerPrediction::Triangle> triangles{
            {{9999,20000,30000.5f},{10001,20000,30000.5f},{10000,19999,30000.5f},{0,0,1}}};
        world.triangles = [&triangles](const Point3F& lo,const Point3F& hi,
                                       std::vector<PlayerPrediction::Triangle>& out) {
            for (const auto& triangle:triangles) {
                const Point3F low{std::min({triangle.a.x,triangle.b.x,triangle.c.x}),
                                  std::min({triangle.a.y,triangle.b.y,triangle.c.y}),
                                  std::min({triangle.a.z,triangle.b.z,triangle.c.z})};
                const Point3F high{std::max({triangle.a.x,triangle.b.x,triangle.c.x}),
                                   std::max({triangle.a.y,triangle.b.y,triangle.c.y}),
                                   std::max({triangle.a.z,triangle.b.z,triangle.c.z})};
                if (high.x>=lo.x&&low.x<=hi.x&&high.y>=lo.y&&low.y<=hi.y&&high.z>=lo.z&&low.z<=hi.z)
                    out.push_back(triangle);
            }
        };
        std::vector<Point3F> hull;
        for (int corner=0;corner<8;++corner)
            hull.push_back({(corner&1)?1.0f:0.0f,(corner&2)?1.0f:0.0f,(corner&4)?1.0f:0.0f});
        const std::vector<std::array<uint32_t,3>> faces{
            {0,6,4},{0,2,6},{1,3,7},{1,7,5},{0,1,5},{0,5,4},
            {2,6,7},{2,7,3},{0,2,3},{0,3,1},{4,5,7},{4,7,6}};
        const auto featureEdges=ShapeCollisionMath::featureEdges(hull,faces);
        assert(featureEdges.size()==18); // TGE emits the triangulation diagonals too.
        std::vector<Point3F> seamVertices{{0,0,0},{1,0,0},{1,1,0},
                                          {0,0,0},{1,1,0},{0,1,0},{9,9,9}};
        std::vector<Point3F> rawSeamVertices=seamVertices;
        std::vector<std::array<uint32_t,3>> seamFaces{{0,1,2},{3,4,5}};
        ShapeCollisionMath::compactVertices(seamVertices,&rawSeamVertices,seamFaces);
        assert(seamVertices.size()==4&&rawSeamVertices.size()==4&&seamFaces.size()==2);
        assert(ShapeCollisionMath::featureEdges(seamVertices,seamFaces).size()==5);
        std::vector<Point3F> transformedDuplicate{{0,0,0},{1,0,0},{0,1,0},
                                                  {0,0,0},{0,-1,0}};
        std::vector<Point3F> sourceDistinct{{0,0,0},{1,0,0},{0,1,0},
                                             {0,0.001f,0},{0,-1,0}};
        std::vector<std::array<uint32_t,3>> distinctFaces{{0,1,2},{3,1,4}};
        ShapeCollisionMath::compactVertices(transformedDuplicate,&sourceDistinct,distinctFaces);
        assert(transformedDuplicate.size()==5&&sourceDistinct.size()==5);
        std::vector<Point3F> malformedVertices{{0,0,0},{1,0,0},{0,1,0},{2,2,2}};
        std::vector<std::array<uint32_t,3>> malformedFaces{{0,1,2},{3,1,99},{0,0,1}};
        ShapeCollisionMath::compactVertices(malformedVertices,malformedFaces);
        assert(malformedVertices.size()==3&&malformedFaces.size()==1);
        VehicleCollisionProbe vehicle;
        vehicle.setHull(hull,featureEdges,faces);
        const TorqueMath::Matrix pose{1,0,0,10000, 0,1,0,20000, 0,0,1,30000, 0,0,0,1};
        // Vehicle::sCollisionTol is 0.07 m; a 0.08 m gap is not a contact.
        triangles={{{9999,19999,30001.08f},{10002,19999,30001.08f},
                    {10000,20002,30001.08f},{0,0,1}}};
        assert(!vehicle.collideAndReport(pose));
        triangles={{{9999,19999,30001.06f},{10002,19999,30001.06f},
                    {10000,20002,30001.06f},{0,0,1}}};
        assert(vehicle.collideAndReport(pose));
        triangles={{{9999,20000,30000.5f},{10001,20000,30000.5f},
                    {10000,19999,30000.5f},{0,0,1}}};
        assert(vehicle.collideAndReport(pose));
        // A small triangle entirely inside the hull has no vertex/edge
        // crossing; it reports a zero (intersecting) convex distance.
        triangles={{{10000.4f,20000.4f,30000.5f},{10000.6f,20000.4f,30000.5f},
                    {10000.5f,20000.6f,30000.5f},{0,0,1}}};
        assert(vehicle.collideAndReport(pose));
        assert(vehicle.contactsHaveNonnegativeDistances(pose));
        assert(vehicle.closestDistance(pose)==0.0f);
        // Vehicle::resolveContacts integrates the T2 spring/damping force
        // into momentum once using dt (400*0.5 at zero penetration speed).
        assert(std::fabs(vehicle.normalContactMomentum(0.5f)-200.0f)<1e-4f);
        assert(std::fabs(vehicle.normalContactMomentum(0.5f,0.2f)-199.8f)<1e-4f);
        assert(std::fabs(vehicle.normalContactMomentum(0.5f,-0.6f))<1e-4f);
        triangles={{{10000,20000.2f,30000.2f},{10000,20000.8f,30000.2f},
                    {10000,20000.2f,30000.8f},{-1,0,0}}};
        assert(vehicle.collideAndReport(pose));
        triangles={{{9999.8f,19999.8f,30000.5f},{10000.4f,19999.8f,30000.5f},
                    {9999.8f,20000.4f,30000.5f},{0,0,1}}};
        const Point3F edgeFaceNormal=vehicle.firstContactNormal(pose);
        assert(edgeFaceNormal.z>0.99f);
        triangles={{{9999,20000,30000.5f},{10001,20000,30000.5f},
                    {10000,19999,30000.5f},{0,0,1}}};
        const TorqueMath::Matrix previousPose{1,0,0,10000, 0,1,0,20000, 0,0,1,30002, 0,0,0,1};
        const TorqueMath::Matrix crossedPose{1,0,0,10000, 0,1,0,20000, 0,0,1,30000, 0,0,0,1};
        assert(vehicle.sweptCollideAndReport(crossedPose,previousPose));
        triangles={{{10000.4f,20000.4f,30000.0f},{10000.6f,20000.4f,30000.1f},
                    {10000.5f,20000.6f,29999.9f},{-0.3713907f,0.5570860f,0.7427814f}}};
        const TorqueMath::Matrix previousXPose{1,0,0,10002, 0,1,0,20000, 0,0,1,30000, 0,0,0,1};
        const TorqueMath::Matrix crossedXPose{1,0,0,9998, 0,1,0,20000, 0,0,1,30000, 0,0,0,1};
        assert(vehicle.sweptCollideAndReport(crossedXPose,previousXPose));
        triangles.clear();
        script.ts()->execute("datablock StaticShapeData(NoHullVehicleTargetData) {};"
                             "new StaticShape(NoHullVehicleTarget) { dataBlock = NoHullVehicleTargetData; "
                             "position = \"10000 20000 30000\"; };");
        assert(EngineObjects::get<ShapeBase>("NoHullVehicleTarget"));
        assert(vehicle.collideAndReport(pose));
        ScriptEngine::instance().deleteScriptObject("NoHullVehicleTarget");
        ScriptEngine::instance().deleteScriptObject("NoHullVehicleTargetData");
        script.ts()->execute("datablock PlayerData(DeepPenArmor) { mass = 90; boxSize = \"4 4 4\"; };"
                             "new Player(DeepPenPlayer) { dataBlock = DeepPenArmor; position = \"10000.5 20000.5 30000.5\"; };");
        assert(EngineObjects::get<PlayerObject>("DeepPenPlayer"));
        assert(vehicle.closestDistance(pose)==0.0f);
        ScriptEngine::instance().deleteScriptObject("DeepPenPlayer");
        ScriptEngine::instance().deleteScriptObject("DeepPenArmor");
        script.ts()->execute("datablock StaticShapeData(DeepHullTargetData) { shapeFile = \"turret_base_large.dts\"; };"
                             "new StaticShape(DeepHullTarget) { dataBlock = DeepHullTargetData; "
                             "position = \"10000.5 20000.5 30000.5\"; scale = \"0.01 0.01 0.01\"; };");
        assert(vehicle.closestDistance(pose)==0.0f);
        assert(vehicle.contactsHaveNonnegativeDistances(pose));
        ScriptEngine::instance().deleteScriptObject("DeepHullTarget");
        ScriptEngine::instance().deleteScriptObject("DeepHullTargetData");
        world.triangles = oldTriangles;
    }
    {
        auto* shapeObject = providerEngine.createEngineObject("ShapeBase", "ShapeBaseAudioProbeObject");
        auto* shape = shapeObject ? dynamic_cast<ShapeBase*>(shapeObject->engine.get()) : nullptr;
        auto* profile = new ScriptObject;
        profile->name = "ShapeBaseAudioProbe";
        profile->className = "AudioProfile";
        providerEngine.assignDatablockId(profile);
        providerEngine.addObject(profile);
        assert(shape);
        assert(profile);
        const int profileIndex = providerEngine.objectId(profile) - (int)DataBlockPack::ObjectIdFirst;
        const auto& audioNatives = utilityScript->getNatives();
        assert(audioNatives.count("shapebase::playaudio") && audioNatives.count("shapebase::stopaudio"));
        assert(shape->playAudio(0, (uint32_t)providerEngine.objectId(profile)));
        assert(shape->soundThreads[0].playing && shape->soundThreads[0].profileId == (uint32_t)profileIndex);
        assert(shape->pendingMask & ShapeBase::SoundMaskN);
        auto soundPacket = [&]() {
            TorqueBitWriter writer;
            GameConnection connection;
            shape->packUpdate(connection, ShapeBase::SoundMaskN, writer);
            V12BitStream stream(writer.data().data(), writer.data().size());
            assert(!stream.readFlag()); // datablock
            assert(!stream.readFlag()); // extended target
            assert(stream.readFlag());  // ShapeBase mask group
            assert(!stream.readFlag()); // damage mask
            assert(stream.readFlag());  // sound mask
            assert(stream.readFlag());  // slot 0 update
            const bool playing = stream.readFlag();
            const int profileId = playing ? (int)stream.readUnsigned(11) : -1;
            assert(!stream.failed());
            return std::pair<bool, int>{playing, profileId};
        };
        const auto startedSound = soundPacket();
        assert(startedSound.first && startedSound.second == profileIndex);
        shape->pendingMask = 0;
        assert(shape->playAudio(0, (uint32_t)providerEngine.objectId(profile)) && shape->pendingMask == 0);
        assert(shape->stopAudio(0));
        assert(!shape->soundThreads[0].playing && (shape->pendingMask & ShapeBase::SoundMaskN));
        const auto stoppedSound = soundPacket();
        assert(!stoppedSound.first && stoppedSound.second == -1);
        assert(!shape->playAudio(4, (uint32_t)providerEngine.objectId(profile)));
        utilityScript->execute("new ShapeBase(ShapeBaseShieldProbe) {};");
        auto* shieldShape=EngineObjects::get<ShapeBase>("ShapeBaseShieldProbe");
        assert(shieldShape&&audioNatives.count("shapebase::playshieldeffect"));
        assert(audioNatives.at("shapebase::playshieldeffect")(
            {VMValue("ShapeBaseShieldProbe"),VMValue("0 4 0")}).toString().empty());
        assert(shieldShape->shieldNormal.x==0.0f&&shieldShape->shieldNormal.y==1.0f&&shieldShape->shieldNormal.z==0.0f);
        TorqueBitWriter shieldWriter;
        GameConnection shieldConnection;
        shieldShape->packUpdate(shieldConnection,ShapeBase::ShieldMask,shieldWriter);
        V12BitStream shieldStream(shieldWriter.data().data(),shieldWriter.data().size());
        V12::PlayerGhostState shieldState;
        assert(V12::readGhostPayload(shieldStream,31,false,{},&shieldState));
        assert(shieldState.hasShield&&std::fabs(shieldState.shieldNormal.x)<0.02f&&
               shieldState.shieldNormal.y>0.99f&&std::fabs(shieldState.shieldNormal.z)<0.02f);
        if (providerEngine.findObject("ShapeBaseShieldProbe"))
            providerEngine.deleteScriptObject("ShapeBaseShieldProbe");
        assert(providerEngine.deleteScriptObject("ShapeBaseAudioProbeObject"));
        assert(providerEngine.deleteScriptObject("ShapeBaseAudioProbe"));
    }
    {
        // netDispatch.cc over real loopback UDP: setNetPort opens the
        // server's port, connect() runs the challenge / connect request, the
        // server's GameConnection gets onConnect(args...) and the client's
        // ServerConnection the server's packets.
        TorqueScript* ts = script.ts();
        uint16_t port = 0;
        {
            const int probe = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            assert(bind(probe, reinterpret_cast<sockaddr*>(&local), sizeof local) == 0);
            socklen_t length = sizeof local;
            assert(getsockname(probe, reinterpret_cast<sockaddr*>(&local), &length) == 0);
            port = ntohs(local.sin_port);
            close(probe);
        }
        ts->execute(
            "function GameConnection::onConnect(%client, %name, %raceGender, %skin, %voice, %voicePitch) {"
            "  $netConnectArgs = %name @ \"|\" @ %raceGender @ \"|\" @ %skin @ \"|\" @ %voice @ \"|\" @ %voicePitch;"
            "  $netClient = %client; $netClientAddress = %client.getAddress();"
            "  commandToClient(%client, 'NetHello', \"world\", 42); }"
            "function GameConnection::onDrop(%client, %reason) { $netDrop = %client @ \":\" @ %reason; }"
            "function ServerConnectionAccepted() { $netAccepted = $netAccepted + 1; }"
            "function serverCmdTorchSmokeJoin(%client, %team) { $netJoinClient = %client; $netJoinTeam = %team; }"
            "function serverCmdUse(%client, %item) { $netUseClient = %client; $netUseItem = %item; }"
            "function onChallengeRequestRejected(%msg) { $netChallengeReject = %msg; }"
            "function onConnectRequestRejected(%msg) { $netConnectReject = %msg; }"
            "function onConnectionToServerLost(%msg) { $netLost = %msg; }");
        ts->setGlobal("$Host::MaxPlayers", VMValue(16));
        ts->setGlobal("$HostGamePlayerCount", VMValue(0));
        ts->setGlobal("$Host::Password", VMValue(""));
        ts->setGlobal("$ServerName", VMValue("Torch Loopback"));
        ts->callFunction("setNetPort", {VMValue((int)port)});
        ts->callFunction("allowConnections", {VMValue(1)});

        GameConnection* clientConnection = nullptr;
        std::vector<std::vector<uint8_t>> clientPackets;
        DemoParser parser;
        bool hello = false, streamBegun = false;
        auto savedStarted = gLocalClientStarted;
        gLocalClientStarted = [&](GameConnection& connection) {
            clientConnection = &connection;
            connection.onServerPacket = [&](const std::vector<uint8_t>& packet) { clientPackets.push_back(packet); };
        };
        auto pump = [&](const std::function<bool()>& done) {
            bool finished = false;
            for (int i = 0; i < 1500 && !(finished = done()); ++i) {
                const double now = Timer::now();
                netInterfaceProcess(now);
                serverNetProcess(now);
                clientNetProcess(now);
                if (!streamBegun && clientConnection) {
                    parser.beginLiveStream(clientConnection->getConnectSequence());
                    streamBegun = true;
                }
                for (const auto& packet : clientPackets) {
                    PacketData pd = parser.parsePacket(packet.data(), packet.size(), -1);
                    for (const auto& event : pd.events)
                        if (event.classId == T2Demo::NetEventClassFirst + 9 &&
                            event.arguments.size() == 3 && event.arguments[0] == "NetHello" &&
                            event.arguments[1] == "world" && event.arguments[2] == "42")
                            hello = true;
                }
                clientPackets.clear();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return finished;
        };
        const std::string address = "127.0.0.1:" + std::to_string(port);
        ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("Tester"), VMValue("Human Male"),
                                     VMValue("beagle"), VMValue("Male1")});
        assert(pump([&] {
            return hello;
        }));
        assert(ts->getGlobal("$netConnectArgs").toString() == "Tester|Human Male|beagle|Male1|");
        assert(ts->getGlobal("$netClientAddress").toString().rfind("IP:127.0.0.1:", 0) == 0);
        assert(ts->getGlobal("$netAccepted").toInt() == 1);
        assert(clientConnection && !clientConnection->isServer);
        auto* serverSide = EngineObjects::get<GameConnection>(ts->getGlobal("$netClient").toString());
        assert(serverSide && serverSide->isServer && serverSide->address.rfind("IP:127.0.0.1:", 0) == 0);
        auto* named = EngineObjects::get<GameConnection>("ServerConnection");
        assert(named == clientConnection && named->address == "IP:127.0.0.1:" + std::to_string(port));
        ScriptObject* clientGroup = ScriptEngine::instance().findObject("ClientGroup");
        assert(clientGroup);

        // A live player joins after mission ghosting through the same tagged
        // RemoteCommandEvent path used by commandToServer('ClientJoinGame').
        ts->execute("commandToServer('TorchSmokeJoin', 0);");
        assert(pump([&] { return !ts->getGlobal("$netJoinClient").toString().empty(); }));
        assert(ts->getGlobal("$netJoinClient").toString() ==
               ts->getGlobal("$netClient").toString());
        assert(ts->getGlobal("$netJoinTeam").toString() == "0");

        // Stock weapon commands are lowercase on the wire but dispatch to the
        // server's capitalized serverCmdUse callback.
        ts->execute("commandToServer('use', \"TargetingLaser\");");
        assert(pump([&] { return !ts->getGlobal("$netUseItem").toString().empty(); }));
        assert(ts->getGlobal("$netUseClient").toString() ==
               ts->getGlobal("$netClient").toString());
        assert(ts->getGlobal("$netUseItem").toString() == "TargetingLaser");

        ClientMoveIn forwardMove;
        forwardMove.y = 32;
        forwardMove.trigger[0] = true;
        assert(clientConnection->pushMove(forwardMove));
        assert(pump([&] { return !serverSide->moves.empty(); }));
        assert(serverSide->moves.front().y == 32 && serverSide->moves.front().trigger[0]);

        // The client's perspective is sent in every GameConnection packet;
        // changing it must reach the server even after the first move.
        clientConnection->firstPerson = false;
        assert(clientConnection->pushMove(ClientMoveIn{}));
        assert(pump([&] { return !serverSide->firstPerson; }));
        clientConnection->firstPerson = true;
        assert(clientConnection->pushMove(ClientMoveIn{}));
        assert(pump([&] { return serverSide->firstPerson; }));

        // handleGamePingRequest: the server answers from $ServerName.
        {
            const int query = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in server{};
            server.sin_family = AF_INET;
            server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            server.sin_port = htons(port);
            const auto request = V12::buildGameQuery(V12::OobGamePingRequest, 0, 0x1234);
            sendto(query, request.data(), request.size(), 0, reinterpret_cast<sockaddr*>(&server), sizeof server);
            fcntl(query, F_SETFL, O_NONBLOCK);
            uint8_t reply[1500];
            ssize_t got = -1;
            pump([&] { got = recv(query, reply, sizeof reply, 0); return got > 0; });
            assert(got > 6 && reply[0] == 16);
            V12BitStream stream(reply + 1, (size_t)got - 1);
            stream.readU8();
            assert(stream.readU32() == 0x1234);
            assert(stream.readHuffmanString() == "VER5");
            assert(stream.readU32() == V12::ProtocolVersion);
            stream.readU32();
            stream.readU32();
            assert(stream.readHuffmanString() == "Torch Loopback");
            close(query);
        }

        // Disconnect() deletes the ServerConnection: GameConnection::onRemove
        // sends the Disconnect, and the server drops the client.
        const std::string serverKey = ts->getGlobal("$netClient").toString();
        ts->execute("ServerConnection.delete();");
        assert(!ScriptEngine::instance().findObject("ServerConnection"));
        assert(pump([&] { return !ts->getGlobal("$netDrop").toString().empty(); }));
        assert(ts->getGlobal("$netDrop").toString() == serverKey + ":");
        assert(!EngineObjects::get<GameConnection>(serverKey));

        // A server with a password turns a wrong one away at the challenge.
        ts->setGlobal("$Host::Password", VMValue("secret"));
        ts->callFunction("connect", {VMValue("IP:" + address), VMValue("wrong"), VMValue("Tester")});
        assert(pump([&] { return !ts->getGlobal("$netChallengeReject").toString().empty(); }));
        assert(ts->getGlobal("$netChallengeReject").toString() == "PASSWORD");
        assert(ts->getGlobal("$netAccepted").toInt() == 1);

        // A full server rejects the connect request.
        ts->setGlobal("$Host::Password", VMValue(""));
        ts->setGlobal("$Host::MaxPlayers", VMValue(0));
        ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("Tester")});
        assert(pump([&] { return !ts->getGlobal("$netConnectReject").toString().empty(); }));
        assert(ts->getGlobal("$netConnectReject").toString() == "CR_SERVERFULL");
        assert(ts->getGlobal("$netAccepted").toInt() == 1);

        ts->callFunction("allowConnections", {VMValue(0)});
        gLocalClientStarted = savedStarted;
    }
    {
        const std::string guiSource(reinterpret_cast<const char*>(gameGuiData.data()), gameGuiData.size());
        utilityScript->registerNative("loadGameGuiLayoutForTest", [&](const auto&) -> VMValue {
            utilityScript->executeNested(guiSource, "gui/GameGui.gui");
            return VMValue(1);
        });
        utilityScript->execute("loadGameGuiLayoutForTest();");
        GuiRenderer gui;
        gui.refresh();
        auto* playerView = gui.findControl("GMW_PlayerModel");
        auto* light = gui.findControl("GMW_LightRdo");
        auto* medium = gui.findControl("GMW_MediumRdo");
        auto* heavy = gui.findControl("GMW_HeavyRdo");
        assert(playerView && light && medium && heavy);
        assert(light->visible && medium->visible && heavy->visible);
        assert(light->posY == 209.0f && medium->posY == 239.0f && heavy->posY == 269.0f);
        assert(playerView->parent && playerView->parent == light->parent &&
               light->parent == medium->parent && medium->parent == heavy->parent);
        const auto& siblings = playerView->parent->children;
        const auto playerIt = std::find(siblings.begin(), siblings.end(), playerView);
        const auto lightIt = std::find(siblings.begin(), siblings.end(), light);
        const auto mediumIt = std::find(siblings.begin(), siblings.end(), medium);
        const auto heavyIt = std::find(siblings.begin(), siblings.end(), heavy);
        assert(playerIt < lightIt && lightIt < mediumIt && mediumIt < heavyIt);
    }
    {
        auto* clientGroup=ScriptEngine::instance().findObject("ClientGroup");
        assert(clientGroup);
        const int originalChildren=clientGroup->internals["__childCount"].toInt();
        utilityScript->execute("new GameConnection(LightningWarningConnection) {};"
                               "new Lightning(LightningWarningProbe) {};");
        auto* connection=EngineObjects::get<GameConnection>("LightningWarningConnection");
        assert(connection);
        clientGroup->internals["__child"+std::to_string(originalChildren)]=VMValue("LightningWarningConnection");
        clientGroup->internals["__childCount"]=VMValue(originalChildren+1);
        const size_t queuedBefore=connection->orderedEventCount();
        assert(utilityScript->getNatives().at("lightning::warningflashes")(
            {VMValue("LightningWarningProbe")}).toString().empty());
        assert(connection->orderedEventCount()==queuedBefore+1);
        Nav::setGlobalRandSeed(1376312589u);
        assert(utilityScript->getNatives().at("lightning::strikerandompoint")(
            {VMValue("LightningWarningProbe")}).toString().empty());
        assert(connection->orderedEventCount()==queuedBefore+2);
        clientGroup->internals.erase("__child"+std::to_string(originalChildren));
        clientGroup->internals["__childCount"]=VMValue(originalChildren);
        assert(ScriptEngine::instance().deleteScriptObject("LightningWarningProbe"));
        assert(ScriptEngine::instance().deleteScriptObject("LightningWarningConnection"));
    }
    {
        Sky realFogSky;
        realFogSky.fogVolumes={{100,0,10,0.9f},{200,10,20,0.9f},{300,20,30,0.9f}};
        realFogSky.setRealFog(1,1.0f,0.0f,0.1f);
        realFogSky.updateRealFog();
        assert(realFogSky.fogVolumes[0].percentage==0.9f&&
               realFogSky.fogVolumes[1].percentage==0.9f&&
               realFogSky.fogVolumes[2].percentage==0.9f);
        realFogSky.stormFogShow(true);
        realFogSky.updateRealFog();
        assert(std::fabs(realFogSky.fogVolumes[0].percentage-0.5f)<1e-6f&&
               realFogSky.fogVolumes[1].percentage==0.0f&&
               std::fabs(realFogSky.fogVolumes[2].percentage-0.8f)<1e-6f);
        realFogSky.updateRealFog();
        assert(std::fabs(realFogSky.fogVolumes[0].percentage-0.1f)<1e-6f&&
               std::fabs(realFogSky.fogVolumes[1].percentage-0.9f)<1e-6f&&
               std::fabs(realFogSky.fogVolumes[2].percentage-0.7f)<1e-6f);
        realFogSky.setRealFog(0,1.0f,0.0f,0.1f);
        const float disabledFog=realFogSky.fogVolumes[0].percentage;
        realFogSky.updateRealFog();
        assert(realFogSky.fogVolumes[0].percentage==disabledFog);
    }
    {
        FileSystem actionFs;
        assert(actionFs.init({base.string()}));
        auto* actionArchive=new Vl2Archive;
        assert(actionArchive->open(shapesPath.c_str()));
        actionFs.addArchive(actionArchive);
        FileSystem* previousFiles=Engine::instance().filesys;
        Game* previousGame=Engine::instance().g;
        Game actionGame;
        Engine::instance().filesys=&actionFs;
        Engine::instance().g=&actionGame;
        utilityScript->execute("datablock PlayerData(EyeFallbackProbeData) { boxSize = \"2 4 6\"; };"
                               "new Player(EyeFallbackProbe) { dataBlock = EyeFallbackProbeData; position = \"3 4 5\"; };");
        auto* eyePlayer=EngineObjects::get<PlayerObject>("EyeFallbackProbe");
        assert(eyePlayer);
        eyePlayer->state.headYaw=0.3f;
        eyePlayer->state.headPitch=-0.2f;
        const auto& eyeNatives=utilityScript->getNatives();
        const VMValue eyeTransform=eyeNatives.at("shapebase::geteyetransform")({VMValue("EyeFallbackProbe")});
        const auto eyeMatrix=TorqueMath::parse(eyeTransform.toString());
        assert(std::fabs(eyeMatrix[3]-3.0f)<1e-4f&&std::fabs(eyeMatrix[7]-4.0f)<1e-4f&&
               std::fabs(eyeMatrix[11]-10.4f)<1e-4f);
        const VMValue eyeVector=eyeNatives.at("shapebase::geteyevector")({VMValue("EyeFallbackProbe")});
        float eyeX=0.0f,eyeY=0.0f,eyeZ=0.0f;
        assert(std::sscanf(eyeVector.toString().c_str(),"%f %f %f",&eyeX,&eyeY,&eyeZ)==3);
        assert(std::fabs(eyeX-std::sin(0.3f)*std::cos(0.2f))<1e-4f&&
               std::fabs(eyeY-std::cos(0.3f)*std::cos(0.2f))<1e-4f&&
               std::fabs(eyeZ-std::sin(0.2f))<1e-4f);
        assert(ScriptEngine::instance().deleteScriptObject("EyeFallbackProbe"));
        assert(ScriptEngine::instance().deleteScriptObject("EyeFallbackProbeData"));
        utilityScript->execute("datablock PlayerData(ActionThreadProbeData) { shapeFile = \"turret_base_large.dts\"; };"
                               "new Player(ActionThreadProbe) { dataBlock = ActionThreadProbeData; };");
        const auto bytes=actionFs.read("shapes/turret_base_large.dts");
        assert(!bytes.empty());
        const auto shape=loadDTS(bytes.data(),bytes.size(),"turret_base_large.dts");
        assert(shape.animations.size()>1);
        const std::string sequence=shape.animations[1].name;
        auto* player=EngineObjects::get<PlayerObject>("ActionThreadProbe");
        assert(player);
        const auto& natives=utilityScript->getNatives();
        const auto setAction=natives.at("player::setactionthread");
        assert(setAction({VMValue("ActionThreadProbe"),VMValue(sequence),VMValue(1),VMValue(0)}).toInt()==1);
        assert(player->action>0&&player->actionHold&&!player->actionFirstPerson);
        assert(setAction({VMValue("ActionThreadProbe"),VMValue(sequence),VMValue(0),VMValue(1)}).toInt()==1);
        assert(player->actionHold==false&&player->actionFirstPerson==true);
        assert(setAction({VMValue("ActionThreadProbe"),VMValue("not-a-sequence")}).toInt()==0);
        assert(ScriptEngine::instance().deleteScriptObject("ActionThreadProbe"));
        assert(ScriptEngine::instance().deleteScriptObject("ActionThreadProbeData"));
        utilityScript->execute("datablock StaticShapeData(DeployProbeData) { shapeFile = \"turret_indoor_deployf.dts\"; };");
        const VMValue deployPurchase=utilityScript->getNatives().at("shapebasedata::checkdeploypurchase")(
            {VMValue("DeployProbeData"),VMValue("1 2 3 0 0 1 0"),VMValue(0.0f)});
        assert(deployPurchase.toInt()==1);
        const VMValue clearDeploy=utilityScript->getNatives().at("shapebasedata::checkdeploypos")(
            {VMValue("DeployProbeData"),VMValue("10000 10000 10000 0 0 1 0")});
        assert(clearDeploy.toInt()==1);
        assert(ScriptEngine::instance().deleteScriptObject("DeployProbeData"));
        Engine::instance().g=previousGame;
        Engine::instance().filesys=previousFiles;
    }
    return 0;
}
