#include "game/show_tool.h"
#include "core/hook_options.h"
#include "sim/static_shapes.h"
#include "sim/target_name.h"
#include "sim/client_targets.h"
#include <strings.h>
#include "render/gui_renderer.h"
#include "render/text_layout.h"
#include "render/gui_menu_bar.h"
#include "render/object_tree.h"
#include "render/commander_map.h"
#include "game/observer_parity.h"
#include "game/live_move.h"
#include "render/shader.h"
#include "render/dts_loader.h"
#include "core/console.h"
#include "core/engine.h"
#include "audio/audio_system.h"
#include "core/timer.h"
#include "core/gui_input.h"
#include "core/gui_geometry.h"
#include "core/input_parity.h"
#include "game/hud_parity.h"
#include "game/hud_nav_projection.h"
#include "game/hud_clock.h"
#include "sim/sim_state.h"
#include "game/eye_candy.h"
#include "game/radar_hud.h"
#include "script/script_engine.h"
#include "sim/engine_classes.h"
#include "script/torquescript.h"
#include <GL/glew.h>
#include <algorithm>
#include <unordered_map>
#include <set>
#include <cstdio>
#include <cmath>
#include <limits>
#include <chrono>
#include <cstring>
#include <cerrno>
#include <cstdlib>
#ifdef TORCH_HAVE_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#endif

struct GuiAviPlayback {
    std::shared_ptr<SoundBuffer> audioBuffer;
    SoundSource* audioSource=nullptr;
#ifdef TORCH_HAVE_FFMPEG
    std::vector<uint8_t> bytes;
    size_t cursor=0;
    AVFormatContext* format=nullptr;
    AVIOContext* io=nullptr;
    AVCodecContext* codec=nullptr;
    AVPacket* packet=nullptr;
    AVFrame* frame=nullptr;
    SwsContext* scaler=nullptr;
    int streamIndex=-1;
    int width=0,height=0;
    double frameInterval=1.0/30.0;
    std::chrono::steady_clock::time_point nextFrame{};
    bool sentFlush=false;

    ~GuiAviPlayback() {
        if (audioBuffer) audioBuffer->destroy();
        if (scaler) sws_freeContext(scaler);
        if (frame) av_frame_free(&frame);
        if (packet) av_packet_free(&packet);
        if (codec) avcodec_free_context(&codec);
        if (format) avformat_close_input(&format);
        if (io) avio_context_free(&io);
    }
    static int readMemory(void* opaque,uint8_t* buffer,int amount) {
        auto* self=static_cast<GuiAviPlayback*>(opaque);
        if (self->cursor>=self->bytes.size()) return AVERROR_EOF;
        const size_t count=std::min((size_t)amount,self->bytes.size()-self->cursor);
        std::memcpy(buffer,self->bytes.data()+self->cursor,count);
        self->cursor+=count;
        return (int)count;
    }
    static int64_t seekMemory(void* opaque,int64_t offset,int whence) {
        auto* self=static_cast<GuiAviPlayback*>(opaque);
        if (whence&AVSEEK_SIZE) return (int64_t)self->bytes.size();
        whence&=~AVSEEK_FORCE;
        int64_t base=0;
        if (whence==SEEK_CUR) base=(int64_t)self->cursor;
        else if (whence==SEEK_END) base=(int64_t)self->bytes.size();
        else if (whence!=SEEK_SET) return AVERROR(EINVAL);
        const int64_t next=base+offset;
        if (next<0||next>(int64_t)self->bytes.size()) return AVERROR(EINVAL);
        self->cursor=(size_t)next;
        return next;
    }
    bool open(std::vector<uint8_t> data) {
        if (data.empty()) return false;
        bytes=std::move(data);
        constexpr int ioBufferSize=32768;
        auto* buffer=(uint8_t*)av_malloc(ioBufferSize);
        if (!buffer) return false;
        io=avio_alloc_context(buffer,ioBufferSize,0,this,&readMemory,nullptr,&seekMemory);
        if (!io) { av_free(buffer); return false; }
        format=avformat_alloc_context();
        if (!format) return false;
        format->pb=io;
        format->flags|=AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&format,nullptr,nullptr,nullptr)<0||avformat_find_stream_info(format,nullptr)<0)
            return false;
        streamIndex=av_find_best_stream(format,AVMEDIA_TYPE_VIDEO,-1,-1,nullptr,0);
        if (streamIndex<0) return false;
        const AVCodec* decoder=avcodec_find_decoder(format->streams[streamIndex]->codecpar->codec_id);
        if (!decoder) return false;
        codec=avcodec_alloc_context3(decoder);
        if (!codec||avcodec_parameters_to_context(codec,format->streams[streamIndex]->codecpar)<0||
            avcodec_open2(codec,decoder,nullptr)<0) return false;
        width=codec->width; height=codec->height;
        if (width<=0||height<=0||width>4096||height>4096) return false;
        scaler=sws_getContext(width,height,codec->pix_fmt,width,height,AV_PIX_FMT_RGBA,SWS_BILINEAR,nullptr,nullptr,nullptr);
        packet=av_packet_alloc(); frame=av_frame_alloc();
        if (!scaler||!packet||!frame) return false;
        const AVRational rate=av_guess_frame_rate(format,format->streams[streamIndex],nullptr);
        const double fps=rate.num>0&&rate.den>0?av_q2d(rate):30.0;
        frameInterval=std::clamp(1.0/fps,1.0/120.0,1.0);
        return true;
    }
    bool decode(std::vector<uint8_t>& rgba) {
        while (true) {
            const int received=avcodec_receive_frame(codec,frame);
            if (received==0) {
                rgba.resize((size_t)width*height*4);
                uint8_t* destination[4]={rgba.data(),nullptr,nullptr,nullptr};
                int strides[4]={width*4,0,0,0};
                sws_scale(scaler,frame->data,frame->linesize,0,height,destination,strides);
                av_frame_unref(frame);
                return true;
            }
            if (received==AVERROR_EOF) return false;
            if (received!=AVERROR(EAGAIN)) return false;
            if (sentFlush) return false;
            int status=av_read_frame(format,packet);
            if (status<0) {
                sentFlush=true;
                avcodec_send_packet(codec,nullptr);
                continue;
            }
            if (packet->stream_index==streamIndex) avcodec_send_packet(codec,packet);
            av_packet_unref(packet);
        }
    }
#else
    bool open(std::vector<uint8_t>) { return false; }
#endif
};

// Torque control lookup is case-insensitive ("OP_VIDEOPane" must find
// "OP_VideoPane" — the Settings dialog builds names from the pane field's
// uppercase "VIDEO").
static std::string lowerKey(const std::string& n) {
    std::string r = n;
    for (auto& c : r) c = (char)tolower((unsigned char)c);
    return r;
}
static bool nameEqual(const std::string& a, const std::string& b) {
    return a.size() == b.size() && lowerKey(a) == lowerKey(b);
}

// The script controls declared inside `parent` (their parent link), in
// creation order, by GUI key (name, or id when unnamed).
static std::vector<std::string> guiChildren(ScriptObject* parent) {
    auto& engine = ScriptEngine::instance();
    std::vector<std::string> names;
    auto addChild = [&](ScriptObject* child) {
        if (!child) return;
        const auto& cls = child->className;
        if (cls.find("Gui") != 0 && cls.find("Shell") != 0 && cls.find("Hud") != 0 &&
            cls != "GameTSCtrl" && cls != "VirtualScrollCtrl" && cls != "VirtualScrollContentCtrl" &&
            !EngineClasses::isA(cls, "GuiControl"))
            return;
        // By id: two controls can share a name (a dialog the script rebuilt), and the id says which.
        names.push_back(std::to_string(engine.objectId(child)));
    };
    auto count = parent->internals.find("__childCount");
    if (count != parent->internals.end()) {
        const int childCount = std::max(0, count->second.toInt());
        for (int i = 0; i < childCount; ++i) {
            auto child = parent->internals.find("__child" + std::to_string(i));
            if (child != parent->internals.end())
                addChild(engine.findObject(child->second.toString().c_str()));
        }
        return names;
    }

    // Older GUI objects may only have a parent back-link and no SimGroup
    // child list; keep the fallback deterministic while honoring that link.
    std::vector<ScriptObject*> kids;
    for (auto& [key, obj] : engine.objects) {
        if (!obj) continue;
        auto pit = obj->internals.find("parent");
        if (pit != obj->internals.end() && engine.findObject(pit->second.toString().c_str()) == parent)
            kids.push_back(obj);
    }
    std::sort(kids.begin(), kids.end(), [](const ScriptObject* a, const ScriptObject* b) { return a->id < b->id; });
    for (auto* kid : kids) addChild(kid);
    return names;
}

static void orderGuiChildren(const std::vector<std::pair<std::string, ScriptObject*>>& objects,
                             GuiRenderer& renderer) {
    for (const auto& [key, object] : objects) {
        if (!object) continue;
        GuiControl* parent = renderer.findControl(key);  // the object's own control, not another of its name
        if (!parent) continue;
        std::vector<GuiControl*> ordered;
        std::unordered_set<GuiControl*> included;
        for (const auto& childName : guiChildren(object)) {
            GuiControl* child = renderer.findControl(childName);
            if (!child || child == parent || !included.insert(child).second) continue;
            if (child->parent && child->parent != parent) {
                auto& oldChildren = child->parent->children;
                oldChildren.erase(std::remove(oldChildren.begin(), oldChildren.end(), child),
                                  oldChildren.end());
            }
            child->parent = parent;
            ordered.push_back(child);
        }
        for (GuiControl* child : parent->children)
            if (child && included.insert(child).second) ordered.push_back(child);
        parent->children = std::move(ordered);
    }
}

static std::vector<std::pair<std::string, ScriptObject*>> guiObjectsInCreationOrder(
        const std::unordered_map<std::string, ScriptObject*>& objects) {
    std::vector<std::pair<std::string, ScriptObject*>> ordered;
    ordered.reserve(objects.size());
    for (const auto& [key, object] : objects)
        if (object) ordered.emplace_back(key, object);
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return a.second->id == b.second->id ? a.first < b.first : a.second->id < b.second->id;
    });
    return ordered;
}

GuiControl* GuiControl::findChild(const std::string& name) {
    for (auto* c : children) if (c && nameEqual(c->name, name)) return c;
    for (auto* c : children) { if (!c) continue; auto* r = c->findChild(name); if (r) return r; }
    return nullptr;
}

// GuiPlayerView shape cache (control name -> loaded shape)
struct PlayerViewBounds {
    Point3F center{0, 0, 0};
    float radius = 1.0f;
};
static std::unordered_map<std::string, PlayerViewBounds> s_playerViewBounds;
static std::unordered_map<std::string, DTSShape> s_playerViewShapes;
static std::unordered_map<std::string, DTSShape> s_playerViewWeapons;

// Open popup dropdowns collected during the dialog pass; drawn last so they
// render on top of sibling/overlay controls (T2 popups are topmost layers).
static std::vector<GuiControl*> s_openPopups;
// GuiShared::deferOverlay: drawn after every control.
static std::vector<std::function<void()>> s_deferredOverlays;
static void drawLaunchPopupList(Renderer& r, GuiControl* ctl, float x, float y);
static void drawPopupDropdownList(Renderer& r, GuiControl* ctl, float x, float y);

void GuiControl::addChild(GuiControl* child) {
    if (!child || child == this) return;
    if (child->parent == this) {
        if (std::find(children.begin(), children.end(), child) != children.end()) return;
    } else if (child->parent) {
        auto& oldChildren = child->parent->children;
        oldChildren.erase(std::remove(oldChildren.begin(), oldChildren.end(), child), oldChildren.end());
    }
    child->parent = this;
    children.push_back(child);
}

// Reusable quad batch (avoids per-frame VAO/VBO/EBO creation)
static uint32_t s_quadVAO{}, s_quadVBO{}, s_quadEBO{};
static bool s_quadBatchInit = false;

static void destroyQuadBatch() {
    if (!s_quadBatchInit) return;
    glDeleteVertexArrays(1, &s_quadVAO);
    glDeleteBuffers(1, &s_quadVBO);
    glDeleteBuffers(1, &s_quadEBO);
    s_quadVAO = s_quadVBO = s_quadEBO = 0;
    s_quadBatchInit = false;
}

static void initQuadBatch() {
    struct SV { float x,y,z; float u,v; float r,g,b,a; };
    glGenVertexArrays(1, &s_quadVAO);
    glGenBuffers(1, &s_quadVBO);
    glGenBuffers(1, &s_quadEBO);
    glBindVertexArray(s_quadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, s_quadVBO);
    glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(SV),0); glEnableVertexAttribArray(0);
    glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,sizeof(SV),(void*)12); glEnableVertexAttribArray(1);
    glVertexAttribPointer(2,4,GL_FLOAT,GL_FALSE,sizeof(SV),(void*)20); glEnableVertexAttribArray(2);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_quadEBO);
    glBindVertexArray(0);
    s_quadBatchInit = true;
}

static void drawQuadBatch(const void* verts, size_t vertSize, const void* indices, size_t indexSize) {
    if (!s_quadBatchInit) initQuadBatch();
    glBindVertexArray(s_quadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, s_quadVBO);
    glBufferData(GL_ARRAY_BUFFER, vertSize, verts, GL_STREAM_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_quadEBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexSize, indices, GL_STREAM_DRAW);
    glDisable(GL_CULL_FACE);
    glDrawElements(GL_TRIANGLES, (GLsizei)(indexSize / sizeof(uint32_t)), GL_UNSIGNED_INT, 0);
}

// Canonical GuiControl identity: exactly one GuiControl per ScriptObject
// name, shared by init(), refresh(), soToGui() and findControl().  Before
// this registry, boot-time method calls minted detached ghost controls
// (pre-init, canvas==NULL), and init() later built a SECOND instance --
// dialogs then pushed the hollow ghost (kids=0, e.g. OptionsDlg rendering
// nothing) while the real subtree sat unused.
static std::unordered_map<std::string, GuiControl*>& createdControls() {
    static std::unordered_map<std::string, GuiControl*> m;
    return m;
}

// Controls are registered by their object's id: names need not be unique
// (inventoryHud.cs makes every row's popup 'INV_Menu'), and a name
// resolves to the newest object that has it.
static std::string controlKey(const std::string& handle) {
    if (ScriptObject* object = ScriptEngine::instance().findObject(handle.c_str()))
        return ScriptEngine::instance().objectKey(object);
    return lowerKey(handle);
}

// The microphone picker, mic gain/gate and output boost live in the retail Sound and Voice panes (same
// layout as t2launch's hook) so they look and behave like stock controls.
static void injectTorchAudioOptions(GuiControl*) {
    static const char kScript[] = R"TS(
function torchPickAudioDevice(%kind, %id) {
   torchSetAudioDevice(%kind, $Torch::AudioDev[%kind, %id]);
}
function OP_TorchInputMenu::onSelect(%this, %id, %text) { torchPickAudioDevice("sources", %id); }
function torchFillAudioMenu(%menu, %kind) {
   %menu.clear();
   %list = torchAudioDevices(%kind);
   %count = getRecordCount(%list);
   %current = torchAudioDevice(%kind);
   %selected = 0;
   for (%i = 0; %i < %count; %i++) {
      %rec = getRecord(%list, %i);
      $Torch::AudioDev[%kind, %i] = getField(%rec, 0);
      %menu.add(getSubStr(getField(%rec, 1), 0, 44), %i);
      if (getField(%rec, 0) $= %current) %selected = %i;
   }
   %menu.setSelected(%selected);
}
function torchAudioSlider(%pane, %name, %y, %max, %value, %cmd) {
   %s = new ShellSliderCtrl(%name) {
      profile = "ShellSliderProfile"; horizSizing = "right"; vertSizing = "bottom";
      position = "183 " @ %y; extent = "170 24"; minExtent = "12 24"; visible = "1";
      range = "0 " @ %max; ticks = "100"; value = %value; command = %cmd;
   };
   %pane.add(%s);
}
function torchAudioLabel(%pane, %text, %y, %w) {
   if (%w $= "") %w = 168;
   %l = new GuiTextCtrl() {
      profile = "ShellTextRightProfile"; horizSizing = "right"; vertSizing = "bottom";
      position = "11 " @ %y; extent = %w SPC 22; minExtent = "8 8"; visible = "1"; text = %text;
   };
   %pane.add(%l);
}
function torchBuildAudioMenus() {
   if ($Torch::AudioMenusBuilt || !isObject(OP_SoundPane) || !isObject(OP_VoicePane)) return;
   $Torch::AudioMenusBuilt = 1;
   if (isObject(OP_AudioBitRateMenu)) OP_AudioBitRateMenu.setVisible(false);
   if (isObject(OP_AudioChannelsMenu)) OP_AudioChannelsMenu.setVisible(false);
   for (%i = 0; %i < OP_SoundPane.getCount(); %i++) {
      %o = OP_SoundPane.getObject(%i);
      if (%o.getClassName() $= "GuiTextCtrl" && (%o.text $= "Bit Rate:" || %o.text $= "Channels:"))
         %o.setVisible(false);
   }
   torchAudioLabel(OP_SoundPane, "Output boost:", 127);
   torchAudioSlider(OP_SoundPane, OP_TorchBoostSlider, 124, torchAudioBoostMax(), torchAudioControl("boost"),
                    "torchSetAudioOutputBoost(OP_TorchBoostSlider.getValue());");
   torchAudioLabel(OP_VoicePane, "Microphone Device:", 312);
   %m = new ShellPopupMenu(OP_TorchInputMenu) {
      profile = "ShellPopupProfile"; horizSizing = "right"; vertSizing = "bottom";
      position = "183 303"; extent = "238 36"; minExtent = "49 36"; visible = "1"; text = "Select Microphone";
      maxLength = "255"; maxPopupHeight = "200"; buttonBitmap = "gui/shll_pulldown";
      rolloverBarBitmap = "gui/shll_pulldownbar_rol"; selectedBarBitmap = "gui/shll_pulldownbar_act"; noButtonStyle = "0";
   };
   OP_VoicePane.add(%m);
   torchAudioLabel(OP_VoicePane, "Noise gate:", 258);
   torchAudioSlider(OP_VoicePane, OP_TorchMicGateSlider, 255, 50, torchAudioControl("gate"),
                    "torchSetMicrophoneGate(OP_TorchMicGateSlider.getValue());");
}
function torchAudioOptionsWake() {
   torchBuildAudioMenus();
   if ($Torch::AudioMenusBuilt) {
      torchFillAudioMenu(OP_TorchInputMenu, "sources");
   }
}
torchAudioOptionsWake();
)TS";
    ScriptEngine::instance().executeString(kScript);
}

static void callGuiChildLifecycle(GuiControl* root, const char* suffix) {
    if (!root) return;
    auto* ts = Engine::instance().script().ts();
    const auto children = root->children;
    const bool sleeping = std::string(suffix) == "::onSleep";
    auto call = [&](GuiControl* child) {
        if (ts) {
            const std::string callback = child->name + suffix;
            if (ts->hasFunction(callback))
                ts->callFunction(callback, {VMValue(child->name)});
        }
    };
    if (sleeping) {
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            callGuiChildLifecycle(*it, suffix);
            call(*it);
        }
    } else {
        for (auto* child : children) {
            call(child);
            callGuiChildLifecycle(child, suffix);
        }
    }
}

GuiRenderer::GuiRenderer() {}
GuiRenderer::~GuiRenderer() {
    commanderTvFeed_.destroy();
    std::unordered_set<GuiControl*> destroyed;
    auto del = [&](auto& self, GuiControl* ctl) -> void {
        if (!ctl || !destroyed.insert(ctl).second) return;
        const auto children = ctl->children;
        ctl->children.clear();
        for (auto* child : children) self(self, child);
        ctl->terraformerPreview.destroy();
        ctl->aviFrameTexture.destroy();
        GuiShared::stopAvi(*ctl);
        delete ctl;
    };
    s_openPopups.clear();
    if (canvas) del(del, canvas);
    for (auto& [name, shape] : s_playerViewShapes)
        for (auto& mesh : shape.meshes) mesh.destroy();
    for (auto& [name, shape] : s_playerViewWeapons)
        for (auto& mesh : shape.meshes) mesh.destroy();
    s_playerViewShapes.clear();
    s_playerViewBounds.clear();
    s_playerViewWeapons.clear();
    destroyQuadBatch();
    createdControls().clear();
}

// Normalize Shell* class names to their Gui* equivalents.
// Torque folded Shell* into Gui* in later versions; the scripts still
// use Shell* names but the rendering/input logic is identical.
static std::string normalizeGuiClassName(const std::string& cn) {
    static const std::map<std::string, std::string> sShellToGui = {
        {"ShellTextEditCtrl",        "GuiTextEditCtrl"},
        {"GuiLoginPasswordCtrl",     "GuiTextEditCtrl"},  // a text edit whose text is masked (the dialog sets password = 1)
        {"ShellToggleButton",        "GuiCheckBoxCtrl"},
        {"ShellRadioButton",         "GuiRadioCtrl"},
        {"ShellBitmapButton",        "GuiBitmapButtonCtrl"},
        {"ShellTextList",            "GuiTextListCtrl"},
        {"ShellScrollCtrl",          "GuiScrollCtrl"},
        {"ShellSliderCtrl",          "GuiSliderCtrl"},
        {"ShellPopupMenu",           "GuiPopUpMenuCtrl"},
        {"ShellFancyTextList",       "GuiTextListCtrl"},
        {"GuiAviBitmapCtrl",         "GuiBitmapCtrl"},
        {"CreatorTree",              "GuiTreeView"},
        {"GuiTreeViewCtrl",           "GuiTreeView"},
        {"ShellFancyArrayScrollCtrl","GuiScrollCtrl"},
        {"VirtualScrollCtrl",        "GuiScrollCtrl"},
        {"ShellChatMemberList",      "GuiTextListCtrl"},
        {"DbgFileView",              "GuiTextListCtrl"},
        {"ShellLoadFileDlg",         "GuiFileDialogCtrl"},
        {"ShellSaveFileDlg",         "GuiFileDialogCtrl"},
        {"GuiCommanderMapCheckbox",  "GuiCheckBoxCtrl"},
        {"GuiCommanderMapButton",     "GuiButtonCtrl"},
        {"GuiCommanderMapPopupMenu",  "GuiPopUpMenuCtrl"},
        {"GuiCommanderNoFocusCtrl",   "GuiControl"},
    };
    auto it = sShellToGui.find(cn);
    return it != sShellToGui.end() ? it->second : cn;
}

static void syncCheckedFromBoundVariable(GuiControl* ctl) {
    if (!ctl || (ctl->className != "GuiCheckBoxCtrl" && ctl->className != "GuiRadioCtrl") ||
        ctl->variable.size() < 2 || ctl->variable[0] != '$')
        return;
    const VMValue value(Console::instance().getStringVariable(ctl->variable.c_str(), ""));
    if (ctl->className == "GuiRadioCtrl")
        ctl->checked = value.toInt() == ctl->id;
    else
        ctl->checked = value.toBool();
}

// The control's state from its script object's fields (GuiControl's
// persistent fields); every field is kept for the profile/cursor lookups.
static void applyScriptFields(GuiControl* ctl, ScriptObject* so) {
    ctl->scriptKey = ScriptEngine::instance().objectKey(so);
    auto parsePair = [&](const std::string& key, float& a, float& b) {
        auto fi = so->fields.find(key);
        if (fi != so->fields.end()) { std::string s = fi->second.toString(); sscanf(s.c_str(), "%f %f", &a, &b); }
    };
    parsePair("position", ctl->posX, ctl->posY);
    parsePair("extent", ctl->extentX, ctl->extentY);
    parsePair("minExtent", ctl->minExtentX, ctl->minExtentY);
    auto fi = so->fields.find("text"); if (fi != so->fields.end()) ctl->text = fi->second.toString();
    fi = so->fields.find("bitmap"); if (fi != so->fields.end()) ctl->bitmap = fi->second.toString();
    fi = so->fields.find("command"); if (fi != so->fields.end()) ctl->command = fi->second.toString();
    fi = so->fields.find("altCommand"); if (fi != so->fields.end()) ctl->altCommand = fi->second.toString();
    fi = so->fields.find("profile"); if (fi != so->fields.end()) ctl->profileName = fi->second.toString();
    fi = so->fields.find("visible"); if (fi != so->fields.end()) ctl->visible = fi->second.toBool();
    fi = so->fields.find("groupNum"); if (fi != so->fields.end()) ctl->groupNum = (int)fi->second.toDouble();
    fi = so->fields.find("id"); if (fi != so->fields.end()) ctl->id = (int)fi->second.toDouble();
    fi = so->fields.find("sel"); if (fi != so->fields.end()) ctl->checked = fi->second.toBool();
    fi = so->fields.find("active"); if (fi != so->fields.end()) ctl->active = fi->second.toBool();
    fi = so->fields.find("variable"); if (fi != so->fields.end()) ctl->variable = fi->second.toString();
    syncCheckedFromBoundVariable(ctl);
    fi = so->fields.find("replaceText");
    if (fi != so->fields.end()) ctl->replaceMenuTextOnSelect = fi->second.toBool();
    fi = so->fields.find("vScrollBar"); if (fi != so->fields.end()) ctl->vScrollBarMode = fi->second.toString();
    fi = so->fields.find("hScrollBar"); if (fi != so->fields.end()) ctl->hScrollBarMode = fi->second.toString();
    for (const auto& [field, value] : so->fields)
        ctl->fields[field] = value.toString();
    fi = so->fields.find("range"); if (fi != so->fields.end()) {
        float lo = 0, hi = 1;
        sscanf(fi->second.toString().c_str(), "%f %f", &lo, &hi);
        ctl->sliderMin = lo; ctl->sliderMax = hi;
    }
    fi = so->fields.find("ticks"); if (fi != so->fields.end()) ctl->sliderTicks = (int)fi->second.toDouble();
    fi = so->fields.find("usePlusMinus"); if (fi != so->fields.end()) ctl->usePlusMinus = fi->second.toBool();
    fi = so->fields.find("noTitleBar"); if (fi != so->fields.end()) ctl->usePlusMinus = !fi->second.toBool(); // repurpose: no titlebar
    fi = so->fields.find("value"); if (fi != so->fields.end()) {
        float v = (float)fi->second.toDouble();
        ctl->hudValue = v;
        ctl->hudValueSet = true;
        if (ctl->className.find("Slider") != std::string::npos) ctl->sliderValue = v;
    }
}

// GuiControl::parentResized: horizSizing/vertSizing move or stretch the
// control by how much its parent's extent changed.
ScriptObject* GuiControl::scriptObject() const {
    const std::string& key = scriptKey.empty() ? name : scriptKey;
    return key.empty() ? nullptr : ScriptEngine::instance().findObject(key.c_str());
}

// The engine class of a control (the renderer normalizes some Shell classes).
static std::string scriptClassOf(const GuiControl* ctl) {
    if (!ctl) return {};
    const std::string& key = ctl->scriptKey.empty() ? ctl->name : ctl->scriptKey;
    if (!key.empty())
        if (ScriptObject* so = ScriptEngine::instance().findObject(key.c_str()))
            return so->className;
    return ctl->className;
}

static bool isCommanderTool(const GuiControl* ctl) {
    if (!ctl || (ctl->className != "GuiCheckBoxCtrl" && ctl->className != "GuiButtonCtrl"))
        return false;
    const auto name = scriptClassOf(ctl);
    return name == "GuiCommanderMapCheckbox" || name == "GuiCommanderMapButton";
}

static void parentResized(GuiControl* ctl, int oldW, int oldH, int newW, int newH) {
    // HudNavDisplay overlays the GameTSCtrl it projects through, so it
    // always covers its parent (its markers span the whole 3D view).
    if (ctl->className == "HudNavDisplay") {
        GuiRenderer::resizeControl(ctl, 0, 0, newW, newH);
        return;
    }
    int x = (int)ctl->posX, y = (int)ctl->posY;
    int w = (int)ctl->extentX, h = (int)ctl->extentY;
    auto mode = [&](const char* key, const char* fallback) {
        auto it = ctl->fields.find(key);
        return it == ctl->fields.end() || it->second.empty() ? std::string(fallback) : it->second;
    };
    std::string horiz = mode("horizSizing", "right");
    std::string vert = mode("vertSizing", "bottom");
    // ShellFancyArrayScrollCtrl lays out its array and its VirtualScrollCtrl
    // itself: both keep their offsets and reach the container's far edges.
    if (scriptClassOf(ctl->parent) == "ShellFancyArrayScrollCtrl") {
        horiz = "width";
        vert = "height";
    }
    if (ctl->className == "GuiCommanderTree" && ctl->parent &&
        ctl->parent->className == "GuiScrollContentCtrl") {
        // The tree fills its scroll viewport horizontally. Treating its
        // authored "left" as a right-edge anchor on the initially unsized
        // content wrapper pushes the rows under the vertical scrollbar.
        GuiRenderer::resizeControl(ctl, 0, y, newW, h);
        return;
    }
    const int dx = newW - oldW, dy = newH - oldH;
    if (strcasecmp(horiz.c_str(), "center") == 0) x = (newW - w) >> 1;
    else if (strcasecmp(horiz.c_str(), "width") == 0) w += dx;
    else if (strcasecmp(horiz.c_str(), "left") == 0) x += dx;
    else if (strcasecmp(horiz.c_str(), "relative") == 0 && oldW != 0) {
        const int left = x * newW / oldW;
        const int right = (x + w) * newW / oldW;
        x = left;
        w = right - left;
    }
    if (strcasecmp(vert.c_str(), "center") == 0) y = (newH - h) >> 1;
    else if (strcasecmp(vert.c_str(), "height") == 0) h += dy;
    else if (strcasecmp(vert.c_str(), "top") == 0) y += dy;
    else if (strcasecmp(vert.c_str(), "relative") == 0 && oldH != 0) {
        const int top = y * newH / oldH;
        const int bottom = (y + h) * newH / oldH;
        y = top;
        h = bottom - top;
    }
    GuiRenderer::resizeControl(ctl, x, y, w, h);
}

void GuiRenderer::resizeControl(GuiControl* ctl, int x, int y, int width, int height) {
    if (!ctl) return;
    width = std::max((int)ctl->minExtentX, width);
    height = std::max((int)ctl->minExtentY, height);
    const int oldW = (int)ctl->extentX, oldH = (int)ctl->extentY;
    ctl->posX = (float)x;
    ctl->posY = (float)y;
    if (width != oldW || height != oldH) {
        ctl->extentX = (float)width;
        ctl->extentY = (float)height;
        for (GuiControl* child : ctl->children)
            if (child) parentResized(child, oldW, oldH, width, height);
    }
    // position/extent are the control's bounds as scripts read them.
    const std::string& key = ctl->scriptKey.empty() ? ctl->name : ctl->scriptKey;
    if (ScriptObject* so = key.empty() ? nullptr : ScriptEngine::instance().findObject(key.c_str())) {
        const std::string position = std::to_string(x) + " " + std::to_string(y);
        const std::string extent = std::to_string((int)ctl->extentX) + " " + std::to_string((int)ctl->extentY);
        so->fields["position"] = VMValue(position);
        so->fields["extent"] = VMValue(extent);
        ctl->fields["position"] = position;
        ctl->fields["extent"] = extent;
    }
}

// Map SDL3 scancodes to the Tribes 2 InputMap key names used by the ActionMap
// scripts (GuiInputCtrl::onInputEvent, GlobalActionMap.bind etc.).
static const std::map<int, const char*>& scancodeKeyNameTable() {
    static const std::map<int, const char*> sKeyNames = {
        {4, "a"}, {5, "b"}, {6, "c"}, {7, "d"}, {8, "e"}, {9, "f"}, {10, "g"},
        {11, "h"}, {12, "i"}, {13, "j"}, {14, "k"}, {15, "l"}, {16, "m"}, {17, "n"},
        {18, "o"}, {19, "p"}, {20, "q"}, {21, "r"}, {22, "s"}, {23, "t"}, {24, "u"},
        {25, "v"}, {26, "w"}, {27, "x"}, {28, "y"}, {29, "z"},
        {30, "1"}, {31, "2"}, {32, "3"}, {33, "4"}, {34, "5"}, {35, "6"}, {36, "7"},
        {37, "8"}, {38, "9"}, {39, "0"},
        {40, "enter"}, {41, "escape"}, {42, "backspace"}, {43, "tab"}, {44, "space"},
        {45, "minus"}, {46, "equals"}, {47, "leftbracket"}, {48, "rightbracket"},
        {49, "backslash"}, {51, "semicolon"}, {52, "apostrophe"}, {53, "grave"},
        {54, "comma"}, {55, "period"}, {56, "slash"}, {57, "capslock"},
        {58, "f1"}, {59, "f2"}, {60, "f3"}, {61, "f4"}, {62, "f5"}, {63, "f6"},
        {64, "f7"}, {65, "f8"}, {66, "f9"}, {67, "f10"}, {68, "f11"}, {69, "f12"},
        {73, "insert"}, {74, "home"}, {75, "pageup"}, {76, "delete"}, {77, "end"},
        {78, "pagedown"}, {79, "right"}, {80, "left"}, {81, "down"}, {82, "up"},
        {83, "numlock"}, {84, "numpaddivide"}, {85, "numpadmultiply"},
        {86, "numpadminus"}, {87, "numpadplus"}, {88, "numpadenter"},
        {89, "numpad1"}, {90, "numpad2"}, {91, "numpad3"}, {92, "numpad4"},
        {93, "numpad5"}, {94, "numpad6"}, {95, "numpad7"}, {96, "numpad8"},
        {97, "numpad9"}, {98, "numpad0"}, {99, "numpaddecimal"},
        {224, "lctrl"}, {225, "lshift"}, {226, "lalt"}, {227, "lmeta"},
        {228, "rctrl"}, {229, "rshift"}, {230, "ralt"}, {231, "rmeta"},
    };
    return sKeyNames;
}

const char* GuiRenderer::scancodeToKeyName(int sc) {
    auto& t = scancodeKeyNameTable();
    auto it = t.find(sc);
    return it != t.end() ? it->second : "";
}

// Reverse lookup: T2 ActionMap key name (e.g. "grave", "f12") -> SDL3 scancode.
// Used to resolve remapped binds (e.g. toggleConsole) into scancodes.
int GuiRenderer::keyNameToScancode(const std::string& name) {
    auto& t = scancodeKeyNameTable();
    // Retail key names are case-insensitive ("G" in voiceBinds.cs is the g key).
    for (auto& [sc, nm] : t)
        if (strcasecmp(name.c_str(), nm) == 0) return sc;
    return -1;
}

// The viewport of the frame being drawn; GUI clip rects are logical units.
static GuiViewport s_renderViewport;
static int s_monitorHudSubject = -1;  // synchronous, scoped to renderPlayHud
namespace {
// Behaviour controls drawn this frame / awake (GuiControl::mAwake).
std::set<GuiControl*> s_behaviorsRendered, s_behaviorsAwake;
// GuiCanvas mouse state.
GuiControl* s_mouseCaptured = nullptr;
GuiControl* s_mouseControl = nullptr;
bool s_mouseLeftDown = false, s_mouseRightDown = false, s_leftMouseLast = false;
int s_mouseLastX = -1, s_mouseLastY = -1;
int s_lastClickCount = 0;
uint32_t s_lastMouseDownTime = 0;
} // namespace
static int s_renderDrawableHeight = 1;

// GuiScrollCtrl hScrollBar/vScrollBar: "alwaysOn", "alwaysOff" or
// "dynamic" (shown when the content overflows).
static bool scrollBarShown(const std::string& mode, bool overflow) {
    if (strcasecmp(mode.c_str(), "alwaysOn") == 0) return true;
    if (strcasecmp(mode.c_str(), "alwaysOff") == 0) return false;
    return overflow;
}

void GuiRenderer::init() {
    // Scripts may already have set the canvas content and pushed dialogs
    // (console_start -> console_end -> PlayOffline); keep them across the
    // rebuild.
    std::vector<std::string> stackNames;
    for (auto* dlg : dialogStack)
        if (dlg && !dlg->name.empty()) stackNames.push_back(dlg->name);
    canvas = nullptr;
    dialogStack.clear();
    lastPushed.clear();
    focusBeforeDialog.clear();
    focusedCtrl = nullptr;
    pressedCtrl = nullptr;
    selectedList = nullptr;
    s_openPopups.clear();
    auto& objs = ScriptEngine::instance().objects;

    // The stock bootstrap names the root control "Canvas".  Keep that
    // script object as the renderer root even when an earlier script path
    // left its class metadata incomplete.
    bool hasCanvas = false;
    for (auto& [objKey, object] : objs) {
        if (!object) continue;
        const std::string name = object->name.empty() ? objKey : object->name;
        if (lowerKey(name) == "canvas") {
            object->className = "GuiCanvas";
            hasCanvas = true;
            break;
        }
    }
    if (!hasCanvas) {
        auto* object = new ScriptObject;
        object->name = "Canvas";
        object->className = "GuiCanvas";
        object->fields["extent"] = VMValue("1024 768");
        object->fields["position"] = VMValue("0 0");
        objs[object->name] = object;
    }

    // First pass: create/adopt GuiControl objects for all GUI-related ScriptObjects
    std::unordered_map<std::string, GuiControl*> controlMap;
    const auto orderedObjects = guiObjectsInCreationOrder(objs);
    for (const auto& [objKey, obj] : orderedObjects) {
        const std::string name = obj->name.empty() ? objKey : obj->name;
        if (obj->className.find("Gui") == 0 || obj->className.find("Shell") == 0 || obj->className.find("Hud") == 0 || obj->className == "GameTSCtrl" ||
            obj->className == "VirtualScrollCtrl" || obj->className == "VirtualScrollContentCtrl" ||
            EngineClasses::isA(obj->className, "GuiControl")) {
            GuiControl*& slot = createdControls()[ScriptEngine::instance().objectKey(obj)];
            GuiControl* ctl = slot;
            if (ctl) {
                // Adopt an existing (possibly ghost) instance: detach from any
                // old parent and drop stale children; fields refresh below.
                if (ctl->parent) {
                    auto& cv = ctl->parent->children;
                    cv.erase(std::remove(cv.begin(), cv.end(), ctl), cv.end());
                    ctl->parent = nullptr;
                }
                ctl->children.clear();
            } else {
                ctl = new GuiControl;
                slot = ctl;
            }
            ctl->name = obj->name;
            ctl->className = normalizeGuiClassName(obj->className);
            applyScriptFields(ctl, obj);

            controlMap[name] = ctl;

            if (ctl->className == "GuiCanvas") {
                canvas = ctl;
            }

            // Wire command execution for clickable controls
            bool isClickable =
                ctl->className.find("Button") != std::string::npos ||
                ctl->className == "GuiCheckBoxCtrl" ||
                ctl->className == "GuiRadioCtrl" ||
                ctl->className == "ShellTabButton" ||
                ctl->className == "GuiTextEditCtrl";
            if (!ctl->command.empty() && isClickable) {
                std::string cmd = ctl->command;
                ctl->onClick = [cmd]() {
                    Console::instance().execute(cmd.c_str());
                };
            }
        }
    }
    if (!canvas)
        Console::instance().printf(LogLevel::Error,
            "GUI: stock GuiCanvas was not created by TorqueScript");

    // Second pass: link parent-child relationships
    for (const auto& [objKey, obj] : orderedObjects) {
        const std::string name = obj->name.empty() ? objKey : obj->name;
        if (obj->className.find("Gui") == 0 || obj->className.find("Shell") == 0 || obj->className.find("Hud") == 0 || obj->className == "GameTSCtrl" ||
            obj->className == "VirtualScrollCtrl" || obj->className == "VirtualScrollContentCtrl" ||
            EngineClasses::isA(obj->className, "GuiControl")) {
            auto ctl = controlMap.find(name);
            if (ctl == controlMap.end()) continue;
            auto pit = obj->internals.find("parent");
            if (pit != obj->internals.end()) {
                std::string pname = pit->second.toString();
                auto pc = controlMap.find(pname);
                if (pc != controlMap.end()) {
                    pc->second->addChild(ctl->second);
                }
            } else if (ctl->second != canvas && canvas) {
                canvas->addChild(ctl->second);
            }
        }
    }

    // Third pass: no extent propagation — each control keeps its declared extent.

    for (const auto& name : stackNames) {
        auto ctl = controlMap.find(name);
        if (ctl != controlMap.end() && ctl->second != canvas) {
            dialogStack.push_back(ctl->second);
            lastPushed[name] = ctl->second;
        }
    }
    orderGuiChildren(orderedObjects, *this);
}

void GuiRenderer::refresh() {
    auto& objs = ScriptEngine::instance().objects;
    const auto orderedObjects = guiObjectsInCreationOrder(objs);
    for (const auto& [objKey, obj] : orderedObjects) {
        const std::string name = obj->name.empty() ? objKey : obj->name;
            if (obj->className.find("Gui") == 0 || obj->className.find("Shell") == 0 || obj->className.find("Hud") == 0 || obj->className == "GameTSCtrl" ||
            obj->className == "VirtualScrollCtrl" || obj->className == "VirtualScrollContentCtrl" ||
            EngineClasses::isA(obj->className, "GuiControl")) {
            if (createdControls().count(ScriptEngine::instance().objectKey(obj))) continue;
            GuiControl*& slot = createdControls()[ScriptEngine::instance().objectKey(obj)];
            GuiControl* ctl = slot;
            if (!ctl) { ctl = new GuiControl; slot = ctl; }
            else if (ctl->parent) { continue; }
            ctl->name = obj->name; ctl->className = normalizeGuiClassName(obj->className);
            applyScriptFields(ctl, obj);
            if (ctl->className == "GuiCanvas") canvas = ctl;
            bool isClickable = ctl->className.find("Button") != std::string::npos || ctl->className == "GuiCheckBoxCtrl" || ctl->className == "GuiRadioCtrl" || ctl->className == "ShellTabButton" || ctl->className == "GuiTextEditCtrl";
            if (!ctl->command.empty() && isClickable) { std::string cmd = ctl->command; ctl->onClick = [cmd]() { Console::instance().execute(cmd.c_str()); }; }
            auto pit = obj->internals.find("parent");
            if (pit != obj->internals.end()) {
                std::string pname = pit->second.toString();
                GuiControl* parent = findControl(pname);
                if (parent) parent->addChild(ctl);
            } else if (ctl != canvas && canvas) { canvas->addChild(ctl); }
        }
    }

    // Link pass #2: map iteration order is arbitrary, so a child can be
    // processed before its parent and skipped. Re-link any control that still
    // has no parent.
    for (const auto& [objKey, obj] : orderedObjects) {
        const std::string name = obj->name.empty() ? objKey : obj->name;
        if (obj->className.find("Gui") == 0 || obj->className.find("Shell") == 0 || obj->className.find("Hud") == 0 || obj->className == "GameTSCtrl" ||
            obj->className == "VirtualScrollCtrl" || obj->className == "VirtualScrollContentCtrl" ||
            EngineClasses::isA(obj->className, "GuiControl")) {
            GuiControl* ctl = findControl(name);
            if (!ctl || ctl->parent) continue;
            auto pit = obj->internals.find("parent");
            if (pit != obj->internals.end()) {
                GuiControl* parent = findControl(pit->second.toString());
                if (parent) parent->addChild(ctl);
            } else if (ctl != canvas && canvas) { canvas->addChild(ctl); }
        }
    }
    orderGuiChildren(orderedObjects, *this);
}



static Texture* t2Bitmap(Renderer& r, const std::string& name);

static bool serverBrowserResizeCursorActive(GuiControl* canvas, int mx, int my);

void GuiRenderer::render() { renderSurface(-1); }

bool GuiRenderer::renderPlayHud(int subjectGhost) {
    return subjectGhost >= 0 && renderSurface(subjectGhost);
}

bool GuiRenderer::renderSurface(int subjectGhost) {
    if (!canvas) return false;
    GuiControl* monitorPlayGui = nullptr;
    if (subjectGhost >= 0) {
        for (auto* dlg : dialogStack) {
            if (dlg && dlg->name == "PlayGui" && dlg->visible) {
                monitorPlayGui = dlg;
                break;
            }
        }
        if (!monitorPlayGui) return false;
    }
    const int previousSubject = s_monitorHudSubject;
    s_monitorHudSubject = subjectGhost;
    auto& r = Engine::instance().renderer();



    // Save projection and view, set orthographic for GUI
    MatrixF savedProj = r.projectionMatrix();
    MatrixF savedView = r.view;
    auto& plat = Engine::instance().platform();
    const int w = plat.drawableWidth(), h = plat.drawableHeight();
    const bool gameCanvas = Engine::instance().game().state() == Game::Playing;
    const GuiViewport viewport = guiViewport(w, h, (float)plat.width(), (float)plat.height());
    s_renderViewport = viewport;
    // GuiCanvas: its extent is the window's; the content and each dialog
    // are sized to it (setContentControl / pushDialogControl, and the
    // canvas resize when the window changes).
    {
        const int canvasW = (int)viewport.logicalWidth, canvasH = (int)viewport.logicalHeight;
        if ((int)canvas->extentX != canvasW || (int)canvas->extentY != canvasH ||
            canvas->posX != 0 || canvas->posY != 0) {
            canvas->posX = canvas->posY = 0;
            canvas->extentX = (float)canvasW;
            canvas->extentY = (float)canvasH;
            if (ScriptObject* so = ScriptEngine::instance().findObject(
                    (canvas->scriptKey.empty() ? canvas->name : canvas->scriptKey).c_str()))
                so->fields["extent"] = VMValue(std::to_string(canvasW) + " " + std::to_string(canvasH));
        }
        for (GuiControl* root : dialogStack)
            if (root && root != canvas &&
                (root->posX != 0 || root->posY != 0 ||
                 (int)root->extentX != canvasW || (int)root->extentY != canvasH))
                resizeControl(root, 0, 0, canvasW, canvasH);
    }
    s_renderDrawableHeight = h;
    GLint oldViewport[4];
    glGetIntegerv(GL_VIEWPORT, oldViewport);
    GLint oldScissor[4];
    glGetIntegerv(GL_SCISSOR_BOX, oldScissor);
    const GLboolean scissorWasOn = glIsEnabled(GL_SCISSOR_TEST);
    glViewport(viewport.x, viewport.y, viewport.width, viewport.height);
    if (gameCanvas) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(viewport.x, viewport.y, viewport.width, viewport.height);
    }
    MatrixF ortho;
    ortho.identity();
    ortho.m[0][0] = 2.0f / viewport.logicalWidth;
    ortho.m[1][1] = -2.0f / viewport.logicalHeight;
    ortho.m[0][3] = -1.0f;
    ortho.m[1][3] = 1.0f;
    r.setProjection(ortho);
    r.setView(MatrixF{});

    // 2D GUI state: disable depth test and face culling
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    if (monitorPlayGui) {
        // The parent pass already handled control lifecycles. Sampling the
        // in-game HUD again must not put unrelated engine controls to sleep.
        renderControl(monitorPlayGui);
        r.flushSpriteBatch();
    } else {
        s_behaviorsRendered.clear();
        // Render dialogs in stack order (front to back) so later-pushed dialogs
        // appear on top of earlier ones (e.g. NewWarriorDlg over GameGui).
        for (auto* dlg : dialogStack) {
            renderControl(dlg);
            r.flushSpriteBatch();
        }
        // GuiControl::sleep: a woken engine control that left the screen.
        for (auto it = s_behaviorsAwake.begin(); it != s_behaviorsAwake.end();) {
            GuiControl* ctl = *it;
            if (s_behaviorsRendered.count(ctl)) { ++it; continue; }
            if (ctl->behavior->awake) ctl->behavior->onSleep(*ctl);
            ctl->behavior->awake = false;
            ctl->behavior->wakeFailed = false;
            if (s_mouseCaptured == ctl) s_mouseCaptured = nullptr;
            if (s_mouseControl == ctl) s_mouseControl = nullptr;
            it = s_behaviorsAwake.erase(it);
        }
    }

    // Open popup dropdowns render LAST (top-most): sibling and overlay
    // controls drawn above must not paint over an open popup list.
    if (!s_openPopups.empty()) {
        r.flushSpriteBatch();
        for (auto* pc : s_openPopups) {
            if (monitorPlayGui || !pc || !pc->visible) continue;
            float px = pc->posX, py = pc->posY;
            for (auto* p = pc->parent; p && p != canvas; p = p->parent) { px += p->posX; py += p->posY; }
            if (pc->className == "GuiPopUpMenuCtrl") drawPopupDropdownList(r, pc, px, py);
            else drawLaunchPopupList(r, pc, px, py);
        }
        s_openPopups.clear();
    }

    if (!s_deferredOverlays.empty()) {
        r.flushSpriteBatch();
        auto overlays = std::move(s_deferredOverlays);
        s_deferredOverlays.clear();
        for (auto& draw : overlays) draw();
        r.flushSpriteBatch();
    }

    // GuiCanvas::renderFrame: the mouse cursor last, the GuiCursor's bitmap
    // at the pointer less its hot spot (a 2x2 red mark when there is none).
    r.flushSpriteBatch();
    const bool softwareCursor = cursorOn_ && showCursor_ && !plat.isRelativeMouse();
    if (!monitorPlayGui) plat.setSoftwareCursor(softwareCursor);
    if (softwareCursor && !monitorPlayGui) {
        int mx = 0, my = 0;
        mapMouse(plat.input().mouseX, plat.input().mouseY, mx, my);
        // Over a server browser column edge (or while dragging one): retail's LeftRightCursor.
        ScriptObject* cursor = nullptr;
        if (serverBrowserResizeCursorActive(canvas, mx, my))
            cursor = ScriptEngine::instance().findObject("LeftRightCursor");
        if (!cursor)
            cursor = defaultCursor_.empty() ? nullptr : ScriptEngine::instance().findObject(defaultCursor_.c_str());
        Texture* tex = cursor ? t2Bitmap(r, Fields::string(cursor, "bitmapName")) : nullptr;
        if (tex) {
            int hx = 0, hy = 0;
            std::sscanf(Fields::string(cursor, "hotSpot", "0 0").c_str(), "%d %d", &hx, &hy);
            const float x0 = (float)(mx - hx), y0 = (float)(my - hy);
            r.drawTexturedRect({x0, y0, 0}, {x0 + (float)tex->width, y0 + (float)tex->height, 0}, tex->id);
        } else {
            r.drawRectFill({(float)mx, (float)my, 0}, {(float)mx + 2, (float)my + 2, 0}, {1, 0, 0, 1});
        }
    }

    // Flush remaining sprite batch before restoring projection
    r.flushSpriteBatch();

    // Restore GL state
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
    glScissor(oldScissor[0], oldScissor[1], oldScissor[2], oldScissor[3]);
    if (!scissorWasOn) glDisable(GL_SCISSOR_TEST);
    r.setProjection(savedProj);
    r.setView(savedView);
    s_monitorHudSubject = previousSubject;
    return true;
}

void GuiRenderer::mapMouse(int physicalX, int physicalY, int& logicalX, int& logicalY) const {
    auto& platform = Engine::instance().platform();
    const GuiViewport viewport = guiViewport(platform.drawableWidth(), platform.drawableHeight(),
        (float)platform.width(), (float)platform.height());
    // SDL reports mouse positions in window coordinates. On a high-DPI
    // display the drawable viewport is larger, so convert before undoing the
    // letterbox/scale used by GL.
    const float pixelX = physicalX * platform.drawableWidth() /
        (float)std::max(1, platform.width());
    const float pixelY = physicalY * platform.drawableHeight() /
        (float)std::max(1, platform.height());
    float x = 0.0f, y = 0.0f;
    if (!guiPhysicalToLogical(viewport, pixelX, pixelY, x, y)) {
        logicalX = logicalY = -1;
        return;
    }
    logicalX = (int)std::floor(x);
    logicalY = (int)std::floor(y);
}

struct ClipRect { float x, y, w, h; };

// Saves the scissor test and box; restore() puts both back, so a nested
// clip never leaves its own box (or the test) behind for later controls.
struct GuiScissorState {
    GLboolean enabled = GL_FALSE;
    GLint box[4]{};
    GuiScissorState() {
        enabled = glIsEnabled(GL_SCISSOR_TEST);
        glGetIntegerv(GL_SCISSOR_BOX, box);
    }
    void restore() const {
        glScissor(box[0], box[1], box[2], box[3]);
        if (enabled) glEnable(GL_SCISSOR_TEST);
        else glDisable(GL_SCISSOR_TEST);
    }
};
struct BmpCell { int x, y, w, h; };

static ScriptObject* getProfile(const std::string& name) {
    ScriptObject* profile = ScriptEngine::instance().findObject(name.c_str());
    if (profile && profile->className == "GuiControlProfile") return profile;
    return nullptr;
}

// Get font from profile's fontType/fontSize. Values referencing TS globals
// (e.g. $ShellButtonFont) are normally already resolved by the script parser;
// if they aren't, fall back to the engine default font. Missing sizes resolve
// to the closest loaded size of the same face (see Renderer::getFont).
static Font* getProfileFont(ScriptObject* prof) {
    if (!prof) return Engine::instance().renderer().getFont();
    auto ft = prof->fields.find("fontType");
    auto fs = prof->fields.find("fontSize");
    std::string name = (ft != prof->fields.end()) ? ft->second.toString() : "";
    int size = (fs != prof->fields.end()) ? fs->second.toInt() : 0;
    if (name.empty() || name[0] == '$' || size <= 0) return Engine::instance().renderer().getFont();
    Font* f = Engine::instance().renderer().getFont(name.c_str(), size);
    return f ? f : Engine::instance().renderer().getFont();
}

// Parse textOffset from profile (two ints: "x y")
static bool getTextOffset(ScriptObject* prof, float& ox, float& oy) {
    if (!prof) return false;
    auto to = prof->fields.find("textOffset");
    if (to == prof->fields.end()) return false;
    int ix = 0, iy = 0;
    if (sscanf(to->second.toString().c_str(), "%d %d", &ix, &iy) >= 2) {
        ox = (float)ix; oy = (float)iy;
        return true;
    }
    return false;
}

// Parse "R G B" or "R G B A" color string (0-255 range)
static bool parseColor(const std::string& s, ColorF& out) {
    int r = 0, g = 0, b = 0, a = 255;
    if (sscanf(s.c_str(), "%d %d %d %d", &r, &g, &b, &a) >= 3) {
        out = {(float)r/255.0f, (float)g/255.0f, (float)b/255.0f, (float)a/255.0f};
        return true;
    }
    return false;
}



// Bitmap array cell detection (GuiControl::createBitmapArray): the separator
// colour is pixel (0,0).
static std::vector<BmpCell> detectBitmapCells(const uint8_t* rgba, int w, int h) {
    std::vector<BmpCell> cells;
    const uint8_t sepR = rgba[0], sepG = rgba[1], sepB = rgba[2];
    auto isSep = [&](int x, int y) {
        int i = (y * w + x) * 4;
        return rgba[i] == sepR && rgba[i+1] == sepG && rgba[i+2] == sepB;
    };
    // Scan rows top-to-bottom
    int y = 0;
    while (y < h) {
        if (isSep(0, y)) { y++; continue; }
        // Find bottom of this cell row
        int rowBot = y;
        while (rowBot < h && !isSep(0, rowBot)) rowBot++;
        // Scan columns left-to-right within this row
        int x = 0;
        while (x < w) {
            if (isSep(x, y)) { x++; continue; }
            int cellL = x, cellR = x;
            while (cellR < w && !isSep(cellR, y)) cellR++;
            cells.push_back({cellL, y, cellR - cellL, rowBot - y});
            x = cellR;
        }
        y = rowBot;
    }
    return cells;
}

// Historical procedural shell generator retained only as reference while the
// native bitmap-array path is completed. It is not part of production code.
#if 0
// Generated shell texture cache (for textures not found in archives)
static std::unordered_map<std::string, Texture*> g_genShellTex;

static void putPixel(std::vector<uint8_t>& p, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    int i = (y * w + x) * 4; p[i] = r; p[i+1] = g; p[i+2] = b; p[i+3] = a;
}
static void fillRect(std::vector<uint8_t>& p, int x, int y, int w, int h, int tw, int th, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    for (int j = y; j < y + h && j < th; j++) for (int i = x; i < x + w && i < tw; i++) putPixel(p, i, j, tw, th, r, g, b, a);
}
static void fillGradV(std::vector<uint8_t>& p, int x, int y, int w, int h, int tw, int th, uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2, uint8_t a = 255) {
    for (int j = y; j < y + h && j < th; j++) {
        float t = (h > 1) ? (float)(j - y) / (h - 1) : 0;
        uint8_t rr = (uint8_t)(r1 + (r2 - r1) * t), gg = (uint8_t)(g1 + (g2 - g1) * t), bb = (uint8_t)(b1 + (b2 - b1) * t);
        for (int i = x; i < x + w && i < tw; i++) putPixel(p, i, j, tw, th, rr, gg, bb, a);
    }
}
static void drawSepLine(std::vector<uint8_t>& p, int x, int y, int w, int h, int tw, int th) {
    // magenta separator
    for (int j = y; j < y + h && j < th; j++) for (int i = x; i < x + w && i < tw; i++) putPixel(p, i, j, tw, th, 255, 0, 255);
}

// Generate a 9-cell (3×3) texture for shell buttons/entries.
// Layout: 3x3 cells of (cellW×cellH) each, magenta separator lines ONLY between cells.
// NO outer margins, matching the original T2 bitmap array layout.
// pixel(0,0) is the first cell's corner (not magenta) so detectBitmapCells
// uses the cell color as base and magenta inner lines as separators.
static Texture* gen9SliceTexture(Renderer& r, const char* path,
    uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2,    // normal
    uint8_t r3, uint8_t g3, uint8_t b3, uint8_t r4, uint8_t g4, uint8_t b4,    // hover
    uint8_t r5, uint8_t g5, uint8_t b5, uint8_t r6, uint8_t g6, uint8_t b6,    // pressed
    int cellW = 8, int cellH = 24)
{
    const int sep = 2;
    int mw = cellW * 3 + sep * 2; // C1 | C2 | C3
    int mh = cellH * 3 + sep * 2; // row1 --- row2 --- row3
    std::vector<uint8_t> pix(mw * mh * 4, 0);
    // Fill separator areas (magenta) — only between cells, no outer margins
    for (int j = 0; j < mh; j++) for (int i = 0; i < mw; i++) {
        int modW = cellW + sep, modH = cellH + sep;
        bool onSep = (i % modW >= cellW) || (j % modH >= cellH);
        if (onSep) putPixel(pix, i, j, mw, mh, 255, 0, 255);
    }
    // Fill each cell with gradient + border
    struct State { uint8_t r1,g1,b1, r2,g2,b2; } states[3] = {
        {r1,g1,b1, r2,g2,b2},
        {r3,g3,b3, r4,g4,b4},
        {r5,g5,b5, r6,g6,b6}
    };
    for (int s = 0; s < 3; s++) {
        int sy = s * (cellH + sep);
        for (int c = 0; c < 3; c++) {
            int cx = c * (cellW + sep);
            fillGradV(pix, cx, sy, cellW, cellH, mw, mh, states[s].r1, states[s].g1, states[s].b1, states[s].r2, states[s].g2, states[s].b2);
            // 1px highlight/shadow border
            for (int i = cx; i < cx + cellW; i++) { putPixel(pix, i, sy, mw, mh, 255,255,255,35); putPixel(pix, i, sy+cellH-1, mw, mh, 0,0,0,50); }
            for (int j = sy; j < sy + cellH; j++) { putPixel(pix, cx, j, mw, mh, 255,255,255,25); putPixel(pix, cx+cellW-1, j, mw, mh, 0,0,0,40); }
        }
    }
    // Pixel(0,0) must be black so detectBitmapCells triggers its magenta fallback
    putPixel(pix, 0, 0, mw, mh, 0, 0, 0);
    auto* tex = new Texture;
    tex->loadRaw(pix.data(), mw, mh, 4);
    r.addTexture(tex);
    g_genShellTex[path] = tex;
    return tex;
}

// Generate a simple single-tile texture (for dialog fills, scroll tracks)
static Texture* genTileTexture(Renderer& r, const char* path, int w, int h,
    uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2)
{
    std::vector<uint8_t> pix(w * h * 4, 0);
    fillGradV(pix, 0, 0, w, h, w, h, r1, g1, b1, r2, g2, b2);
    // Add subtle noise
    srand(42);
    for (int i = 0; i < w * h * 4; i += 4) {
        int n = (rand() % 32) - 16;
        pix[i] = (uint8_t)std::max(0, std::min(255, (int)pix[i] + n));
        pix[i+1] = (uint8_t)std::max(0, std::min(255, (int)pix[i+1] + n));
        pix[i+2] = (uint8_t)std::max(0, std::min(255, (int)pix[i+2] + n));
    }
    auto* tex = new Texture;
    tex->loadRaw(pix.data(), w, h, 4);
    r.addTexture(tex);
    g_genShellTex[path] = tex;
    return tex;
}

// Generate scrollbar textures (thumb + field as simple bars)
static Texture* genScrollTexture(Renderer& r, const char* path, bool vert, uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2) {
    int w = vert ? 12 : 64, h = vert ? 64 : 12;
    std::vector<uint8_t> pix(w * h * 4, 0);
    fillGradV(pix, 0, 0, w, h, w, h, r1, g1, b1, r2, g2, b2);
    // Border
    for (int i = 0; i < w; i++) { putPixel(pix, i, 0, w, h, 255,255,255,30); putPixel(pix, i, h-1, w, h, 0,0,0,40); }
    for (int j = 0; j < h; j++) { putPixel(pix, 0, j, w, h, 255,255,255,20); putPixel(pix, w-1, j, w, h, 0,0,0,30); }
    auto* tex = new Texture;
    tex->loadRaw(pix.data(), w, h, 4);
    r.addTexture(tex);
    g_genShellTex[path] = tex;
    return tex;
}

static Texture* generateShellTexture(Renderer& r, const char* name) {
    // Check cache
    auto it = g_genShellTex.find(name);
    if (it != g_genShellTex.end()) return it->second;

    std::string n = name;
    if (n == "shll_button.png") {
        return gen9SliceTexture(r, name,
            80,80,100, 60,60,80,   // normal
            100,120,160, 80,100,140, // hover
            60,60,80, 45,45,60,     // pressed
            6, 24);
    } else if (n == "shll_entryfield.png") {
        return gen9SliceTexture(r, name,
            55,55,65, 40,40,50,   // normal (darker, inset look)
            60,60,70, 45,45,55,   // hover
            50,50,60, 35,35,45,   // pressed
            6, 22);
    } else if (n == "shll_radio.png") {
        // Simple radio button: 16×16 circle
        std::vector<uint8_t> pix(16*16*4, 0);
        for (int j = 0; j < 16; j++) for (int i = 0; i < 16; i++) {
            float dx = i - 7.5f, dy = j - 7.5f, d = sqrtf(dx*dx + dy*dy);
            if (d < 7.5f) {
                float bright = 80 + 40 * (1 - d/7.5f);
                putPixel(pix, i, j, 16, 16, (uint8_t)bright, (uint8_t)(bright*0.8f), (uint8_t)(bright*0.9f));
            }
        }
        auto* tex = new Texture; tex->loadRaw(pix.data(), 16, 16, 4); r.addTexture(tex); g_genShellTex[name] = tex; return tex;
    } else if (n == "shll_checkbox.png") {
        // Checkbox: 14x14 square with border and inner fill area
        const int sz = 14;
        std::vector<uint8_t> pix(sz*sz*4, 0);
        for (int j = 0; j < sz; j++) for (int i = 0; i < sz; i++) {
            bool border = (i == 0 || i == sz-1 || j == 0 || j == sz-1);
            bool inner = (i >= 2 && i <= sz-3 && j >= 2 && j <= sz-3);
            if (border) {
                putPixel(pix, i, j, sz, sz, 90, 90, 110);
            } else if (inner) {
                putPixel(pix, i, j, sz, sz, 40, 40, 50);
            }
        }
        auto* tex = new Texture; tex->loadRaw(pix.data(), sz, sz, 4); r.addTexture(tex); g_genShellTex[name] = tex; return tex;
    } else if (n == "shll_scroll_vertbar.png") {
        return genScrollTexture(r, name, true, 100,100,120, 70,70,90);
    } else if (n == "shll_scroll_vertfield.png") {
        return genScrollTexture(r, name, true, 45,45,55, 35,35,45);
    } else if (n == "shll_scroll_horzbar.png") {
        return genScrollTexture(r, name, false, 100,100,120, 70,70,90);
    } else if (n == "shll_scroll_horzfield.png") {
        return genScrollTexture(r, name, false, 45,45,55, 35,35,45);
    } else if (n == "dlg_fieldfill.png") {
        return genTileTexture(r, name, 64, 64, 55,55,65, 35,35,45);
    } else if (n == "dlg_frame_edge.png") {
        return genTileTexture(r, name, 8, 8, 70,70,85, 50,50,65);
    } else if (n == "dlg_titletab.png") {
        return gen9SliceTexture(r, name,
            100,120,160, 80,100,140,
            100,120,160, 80,100,140,
            100,120,160, 80,100,140,
            6, 28);
    }
    return nullptr;
}
#endif

// TextureManager::loadBitmapInstance as shipped: a script's bitmap name is
// relative to textures/ ("gui/ret_blaster"); the file system tries the
// extensions (.jpg, .png, .gif, .bmp, .bm8) after the name as given.
static Texture* t2Bitmap(Renderer& r, const std::string& name) {
    if (name.empty()) return nullptr;
    Texture* t = r.loadTexture(("textures/" + name).c_str());
    return t && t->loaded ? t : nullptr;
}

// --- Engine GUI classes (GuiControlBehavior) --------------------------------

namespace {
std::map<std::string, GuiBehaviors::Factory>& behaviorFactories() {
    static std::map<std::string, GuiBehaviors::Factory> factories;
    return factories;
}
} // namespace

void GuiBehaviors::registerClass(const std::string& className, Factory factory) {
    behaviorFactories()[className] = std::move(factory);
}

std::shared_ptr<GuiControlBehavior> GuiBehaviors::create(const std::string& className) {
    auto it = behaviorFactories().find(className);
    return it == behaviorFactories().end() ? nullptr : it->second();
}

namespace {

struct EditorRay { Point3F origin{}, direction{0,0,-1}; float maxDistance=0.0f; };

static bool editorUnproject(const MatrixF& inverse, float x, float y, float z, Point3F& result) {
    const float in[4]={x,y,z,1.0f};
    float out[4]{};
    for (int row=0;row<4;++row)
        for (int col=0;col<4;++col) out[row]+=inverse.m[row][col]*in[col];
    if (!std::isfinite(out[3])||std::abs(out[3])<1e-8f) return false;
    result={out[0]/out[3],out[1]/out[3],out[2]/out[3]};
    return std::isfinite(result.x)&&std::isfinite(result.y)&&std::isfinite(result.z);
}

static bool editorRay(const GuiControl& ctl, const GuiEvent& event, EditorRay& ray) {
    Renderer& renderer=Engine::instance().renderer();
    if (!renderer.hasSceneCamera||ctl.extentX<=0||ctl.extentY<=0) return false;
    float left,top;
    GuiShared::canvasPosition(ctl,left,top);
    const float x=2.0f*(event.x-left)/ctl.extentX-1.0f;
    const float y=1.0f-2.0f*(event.y-top)/ctl.extentY;
    const MatrixF inverse=renderer.sceneViewProjection.inverse();
    Point3F nearPoint,farPoint;
    if (!editorUnproject(inverse,x,y,-1.0f,nearPoint)||!editorUnproject(inverse,x,y,1.0f,farPoint)) return false;
    ray.origin=nearPoint;
    const float dx=farPoint.x-nearPoint.x,dy=farPoint.y-nearPoint.y,dz=farPoint.z-nearPoint.z;
    const float length=std::sqrt(dx*dx+dy*dy+dz*dz);
    if (length<1e-8f) return false;
    ray.direction={dx/length,dy/length,dz/length};
    ray.maxDistance=length;
    return true;
}

static bool editorRayTriangle(const EditorRay& ray, const Point3F& a, const Point3F& b,
                              const Point3F& c, float& distance) {
    const Point3F edge1{b.x-a.x,b.y-a.y,b.z-a.z};
    const Point3F edge2{c.x-a.x,c.y-a.y,c.z-a.z};
    const Point3F p{ray.direction.y*edge2.z-ray.direction.z*edge2.y,
                    ray.direction.z*edge2.x-ray.direction.x*edge2.z,
                    ray.direction.x*edge2.y-ray.direction.y*edge2.x};
    const float determinant=edge1.x*p.x+edge1.y*p.y+edge1.z*p.z;
    if (std::abs(determinant)<1e-8f) return false;
    const float inverse=1.0f/determinant;
    const Point3F t{ray.origin.x-a.x,ray.origin.y-a.y,ray.origin.z-a.z};
    const float u=(t.x*p.x+t.y*p.y+t.z*p.z)*inverse;
    if (u<0||u>1) return false;
    const Point3F q{t.y*edge1.z-t.z*edge1.y,t.z*edge1.x-t.x*edge1.z,t.x*edge1.y-t.y*edge1.x};
    const float v=(ray.direction.x*q.x+ray.direction.y*q.y+ray.direction.z*q.z)*inverse;
    if (v<0||u+v>1) return false;
    const float hit=(edge2.x*q.x+edge2.y*q.y+edge2.z*q.z)*inverse;
    if (hit<=0) return false;
    distance=hit;
    return true;
}

class WorldEditorBehavior final : public GuiControlBehavior {
    struct DragItem { std::string name; Point3F start,axis,scale{1,1,1}; float angle=0; };
    std::vector<DragItem> dragItems;
    bool dragging=false;
    bool orbiting=false;
    bool hadFreeCam=false;
    Point3F savedFreeCamPos{},savedFreeCamTarget{};
    int lastMouseX=0,lastMouseY=0;
    int dragStartX=0;
    float dragPlaneZ=0;
    Point3F dragAnchor{};

    static std::vector<int> selection(const GuiControl& ctl) {
        std::vector<int> ids;
        const int count=std::clamp(std::atoi(GuiShared::field(ctl,"worldEditorSelectionCount").c_str()),0,65536);
        for (int i=0;i<count;++i) {
            const std::string key="worldEditorSelection"+std::to_string(i);
            const int id=std::atoi(GuiShared::field(ctl,key.c_str()).c_str());
            if (id>0) ids.push_back(id);
        }
        return ids;
    }

    static bool intersectPlane(const EditorRay& ray, float z, Point3F& point) {
        // GUI world rays are Y-up; mission object transforms use Torque Z-up.
        const Point3F origin{ray.origin.x,-ray.origin.z,ray.origin.y};
        const Point3F direction{ray.direction.x,-ray.direction.z,ray.direction.y};
        if (std::abs(direction.z)<1e-8f) return false;
        const float t=(z-origin.z)/direction.z;
        if (t<0||!std::isfinite(t)) return false;
        point={origin.x+direction.x*t,origin.y+direction.y*t,z};
        return true;
    }

    static std::string pickObject(const EditorRay& ray) {
        const auto& objects=Engine::instance().game().world().objects();
        float nearest=std::numeric_limits<float>::infinity();
        std::string selected;
        for (const auto& object:objects) {
            if (!object.visible||!object.collidable) continue;
            const Point3F center=Math::torquePointToYUp(object.pos);
            const float radius=std::max(0.1f,object.boundsRadius*
                std::max({std::abs(object.scale.x),std::abs(object.scale.y),std::abs(object.scale.z)}));
            const float ox=ray.origin.x-center.x,oy=ray.origin.y-center.y,oz=ray.origin.z-center.z;
            const float b=ox*ray.direction.x+oy*ray.direction.y+oz*ray.direction.z;
            const float c=ox*ox+oy*oy+oz*oz-radius*radius;
            const float discriminant=b*b-c;
            if (discriminant<0) continue;
            const float sphereHit=-b-std::sqrt(discriminant);
            if (sphereHit<0||sphereHit>=nearest) continue;
            float objectHit=std::numeric_limits<float>::infinity();
            if (object.shape&&object.shape->loaded) {
                MatrixF rotation;
                const float axisLength=std::sqrt(object.rot.x*object.rot.x+object.rot.y*object.rot.y+object.rot.z*object.rot.z);
                if (axisLength>1e-8f)
                    rotation=Math::torqueRotationToYUp({object.rot.x/axisLength,object.rot.y/axisLength,object.rot.z/axisLength},
                                                       -Math::DEG2RAD(object.rotAngleDeg));
                rotation=rotation*Math::torqueScaleToYUp(object.scale);
                rotation.setTranslation(center);
                rotation=rotation*object.shape->upOrientation();
                for (const auto& mesh:object.shape->meshes) {
                    for (size_t i=0;i+2<mesh.indices.size();i+=3) {
                        Point3F vertices[3];
                        bool valid=true;
                        for (int k=0;k<3;++k) {
                            const uint32_t index=mesh.indices[i+k];
                            if (index>=mesh.vertices.size()) { valid=false; break; }
                            vertices[k]=rotation.transform(mesh.vertices[index].pos);
                        }
                        float t;
                        if (valid&&editorRayTriangle(ray,vertices[0],vertices[1],vertices[2],t)&&t<objectHit)
                            objectHit=t;
                    }
                }
            }
            const float hit=std::isfinite(objectHit)?objectHit:sphereHit;
            if (hit>ray.maxDistance) continue;
            if (hit<nearest) nearest=hit,selected=object.objectName;
        }
        return selected;
    }

    static bool project(const Renderer& renderer, const Point3F& point, float& x, float& y) {
        if (!renderer.hasSceneCamera) return false;
        const auto& m=renderer.sceneViewProjection.m;
        const Point3F yUp=Math::torquePointToYUp(point);
        const float clipX=m[0][0]*yUp.x+m[0][1]*yUp.y+m[0][2]*yUp.z+m[0][3];
        const float clipY=m[1][0]*yUp.x+m[1][1]*yUp.y+m[1][2]*yUp.z+m[1][3];
        const float clipZ=m[2][0]*yUp.x+m[2][1]*yUp.y+m[2][2]*yUp.z+m[2][3];
        const float clipW=m[3][0]*yUp.x+m[3][1]*yUp.y+m[3][2]*yUp.z+m[3][3];
        if (clipW<=1e-8f) return false;
        const float ndcX=clipX/clipW,ndcY=clipY/clipW,ndcZ=clipZ/clipW;
        if (ndcZ<-1.0f||ndcZ>1.0f) return false;
        x=(ndcX+1.0f)*512.0f;
        y=(1.0f-ndcY)*384.0f;
        return true;
    }

public:
    bool onWake(GuiControl&) override {
        Game& game=Engine::instance().game();
        hadFreeCam=game.isFreeCamActive();
        savedFreeCamPos=game.getFreeCamPos();
        savedFreeCamTarget=game.getFreeCamTarget();
        if (Engine::instance().hasRenderer()) {
            auto& renderer=Engine::instance().renderer();
            if (renderer.hasSceneCamera) {
                game.setFreeCamPos(renderer.cameraPos);
                game.setFreeCamTarget(renderer.cameraTarget);
                game.setFreeCamActive(true);
            }
        }
        awake=true;
        return true;
    }
    void onSleep(GuiControl&) override {
        Game& game=Engine::instance().game();
        if (!hadFreeCam) game.setFreeCamActive(false);
        else {
            game.setFreeCamPos(savedFreeCamPos);
            game.setFreeCamTarget(savedFreeCamTarget);
            game.setFreeCamActive(true);
        }
        awake=false;
        dragging=false;
        orbiting=false;
        dragItems.clear();
    }

    void onMouseDown(GuiControl& ctl,const GuiEvent& event) override {
        EditorRay ray;
        if (!editorRay(ctl,event,ray)) return;
        const std::string objectName=pickObject(ray);
        auto* ts=Engine::instance().script().ts();
        if (!ts) return;
        if (!(event.modifier&modifierShift)) ts->callObjectMethod(ctl.name,"clearSelection",{});
        if (!objectName.empty()) {
            int id=0;
            if (ScriptObject* object=ScriptEngine::instance().findObject(objectName.c_str()))
                id=ScriptEngine::instance().objectId(object);
            else for (const auto& mission:ScriptEngine::instance().missionObjects())
                if (mission.name==objectName) { id=mission.id; break; }
            if (id) ts->callObjectMethod(ctl.name,"selectObject",{VMValue(id)});
        }
        dragItems.clear();
        const auto ids=selection(ctl);
        for (int id:ids) {
            ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str());
            std::string name=object?object->name:std::string();
            if (name.empty()) for (const auto& mission:ScriptEngine::instance().missionObjects())
                if (mission.id==id) { name=mission.name; break; }
            if (name.empty()) continue;
            Point3F position{};
            auto& world=Engine::instance().game().world();
            if (world.getMissionObjectPosition(name,position)) {
                DragItem item;
                item.name=name;
                item.start=position;
                world.getMissionObjectRotation(item.name,item.axis,item.angle);
                world.getMissionObjectScale(item.name,item.scale);
                dragItems.push_back(item);
            }
        }
        if (!objectName.empty()&&!dragItems.empty()) {
            ts->callObjectMethod(ctl.name,"addUndoState",{});
            dragPlaneZ=dragItems.front().start.z;
            dragStartX=event.x;
            dragging=intersectPlane(ray,dragPlaneZ,dragAnchor);
        } else dragging=false;
    }

    void onMouseDragged(GuiControl& ctl,const GuiEvent& event) override {
        if (orbiting) {
            Game& game=Engine::instance().game();
            const Point3F target=game.getFreeCamTarget();
            const Point3F camera=game.getFreeCamPos();
            Point3F offset{target.x-camera.x,target.y-camera.y,target.z-camera.z};
            const float distance=std::sqrt(offset.x*offset.x+offset.y*offset.y+offset.z*offset.z);
            if (distance>0.01f) {
                float yaw=std::atan2(offset.x,offset.z);
                float pitch=std::asin(Math::clamp(offset.y/distance,-1.0f,1.0f));
                yaw-=(event.x-lastMouseX)*0.005f;
                pitch=Math::clamp(pitch+(lastMouseY-event.y)*0.005f,-1.45f,1.45f);
                const float cp=std::cos(pitch);
                game.setFreeCamPos({target.x-std::sin(yaw)*cp*distance,
                                    target.y-std::sin(pitch)*distance,
                                    target.z-std::cos(yaw)*cp*distance});
                game.setFreeCamTarget(target);
            }
            lastMouseX=event.x; lastMouseY=event.y;
            return;
        }
        if (!dragging) return;
        const std::string mode=GuiShared::field(ctl,"worldEditorMode","move");
        auto& world=Engine::instance().game().world();
        if (mode=="move") {
            EditorRay ray;
            Point3F point;
            if (!editorRay(ctl,event,ray)||!intersectPlane(ray,dragPlaneZ,point)) return;
            const Point3F delta{point.x-dragAnchor.x,point.y-dragAnchor.y,0};
            for (const auto& item:dragItems)
                world.setMissionObjectPosition(item.name,{item.start.x+delta.x,item.start.y+delta.y,item.start.z});
        } else if (mode=="rotate") {
            const float delta=(event.x-dragStartX)*0.5f;
            for (const auto& item:dragItems) {
                const Point3F axis=(item.axis.x==0&&item.axis.y==0&&item.axis.z==0)
                    ? Point3F{0,0,1} : item.axis;
                world.setMissionObjectRotation(item.name,axis,item.angle+delta);
            }
        } else if (mode=="scale") {
            const float factor=std::clamp(std::exp((event.x-dragStartX)*0.01f),0.01f,100.0f);
            for (const auto& item:dragItems)
                world.setMissionObjectScale(item.name,{item.scale.x*factor,item.scale.y*factor,item.scale.z*factor});
        }
    }

    void onMouseUp(GuiControl&,const GuiEvent&) override { dragging=false; dragItems.clear(); }
    void onRightMouseDown(GuiControl&,const GuiEvent& event) override {
        orbiting=true;
        lastMouseX=event.x;
        lastMouseY=event.y;
    }
    void onRightMouseUp(GuiControl&,const GuiEvent&) override { orbiting=false; }

    void onRender(GuiControl&,float,float) override {
        if (!Engine::instance().hasRenderer()) return;
        Renderer& renderer=Engine::instance().renderer();
        auto& world=Engine::instance().game().world();
        for (const auto& object:world.objects()) {
            ScriptObject* script=ScriptEngine::instance().findObject(object.objectName.c_str());
            bool selected=script&&script->fields["selected"].toBool();
            if (!selected) for (const auto& mission:ScriptEngine::instance().missionObjects())
                if (mission.name==object.objectName) {
                    auto it=mission.fields.find("selected");
                    selected=it!=mission.fields.end()&&it->second.toBool();
                    break;
                }
            if (!selected) continue;
            float x,y;
            if (!project(renderer,object.pos,x,y)) continue;
            const float radius=std::clamp(object.boundsRadius*2.0f,5.0f,40.0f);
            constexpr float width=2.0f;
            const ColorF color{1.0f,0.85f,0.15f,1.0f};
            renderer.drawRectFill({x-radius,y-radius,0},{x+radius,y-radius+width,0},color);
            renderer.drawRectFill({x-radius,y+radius-width,0},{x+radius,y+radius,0},color);
            renderer.drawRectFill({x-radius,y-radius,0},{x-radius+width,y+radius,0},color);
            renderer.drawRectFill({x+radius-width,y-radius,0},{x+radius,y+radius,0},color);
        }
    }
};

} // namespace

void registerWorldEditorBehavior() {
    GuiBehaviors::registerClass("WorldEditor", [] { return std::make_shared<WorldEditorBehavior>(); });
}

Texture* GuiShared::bitmap(const std::string& name) {
    return t2Bitmap(Engine::instance().renderer(), name);
}

static std::shared_ptr<GuiAviPlayback> openGuiAviPlayback(GuiControl& control,const std::string& filename) {
#ifdef TORCH_HAVE_FFMPEG
    const auto bytes=Engine::instance().fs().read(filename.c_str());
    if (bytes.empty()) return {};
    auto playback=std::make_shared<GuiAviPlayback>();
    if (!playback->open(bytes)) return {};
    const std::string waveFile=GuiShared::field(control,"wavFilename");
    if (!waveFile.empty()) {
        const auto waveBytes=Engine::instance().fs().read(waveFile.c_str());
        if (!waveBytes.empty()) {
            auto buffer=std::make_shared<SoundBuffer>();
            if (buffer->loadWav(waveBytes.data(),waveBytes.size())) playback->audioBuffer=std::move(buffer);
            else buffer->destroy();
        }
    }
    return playback;
#else
    (void)filename;
    return {};
#endif
}

void GuiShared::setAviFilename(GuiControl& control,const std::string& filename) {
    stopAvi(control);
    if (control.aviPlayback&&control.aviPlayback->audioBuffer)
        control.aviPlayback->audioBuffer->destroy();
    control.aviPlayback.reset();
    control.aviFrameTexture.destroy();
    control.fields["aviFileName"]=filename;
    control.bitmap=filename;
#ifdef TORCH_HAVE_FFMPEG
    control.aviPlayback=openGuiAviPlayback(control,filename);
    control.fields["done"]=control.aviPlayback?"0":"1";
#else
    control.fields["done"]="1";
#endif
}

bool GuiShared::playAvi(GuiControl& control,const std::string& filename) {
    if (control.aviPlayback&&GuiShared::field(control,"aviPlaying")=="1") return false;
#ifdef TORCH_HAVE_FFMPEG
    auto playback=control.aviPlayback;
    if (!playback||GuiShared::field(control,"aviFileName",control.bitmap)!=filename) {
        stopAvi(control);
        playback=openGuiAviPlayback(control,filename);
    }
    if (!playback) {
        control.fields["aviPlaying"]="0";
        control.fields["done"]="1";
        return false;
    }
    std::vector<uint8_t> frame;
    if (!playback->decode(frame)) {
        control.aviPlayback.reset();
        control.fields["aviPlaying"]="0";
        control.fields["done"]="1";
        return false;
    }
    control.aviFrameTexture.loadRaw(frame.data(),playback->width,playback->height,4);
    playback->nextFrame=std::chrono::steady_clock::now()+
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(playback->frameInterval));
    control.aviPlayback=playback;
    control.fields["aviFileName"]=filename;
    control.fields["aviPlaying"]="1";
    control.fields["aviFrame"]="1";
    control.fields["done"]="0";
    if (playback->audioBuffer&&Engine::instance().audio().isInitialized()) {
        if (SoundSource* source=Engine::instance().audio().createSource(false,5)) {
            source->setRelative(true);
            source->setVolume(1.0f);
            source->play(playback->audioBuffer.get());
            playback->audioSource=source;
        }
    }
    return true;
#else
    (void)filename;
    control.fields["aviPlaying"]="0";
    control.fields["done"]="1";
    return false;
#endif
}

void GuiShared::stopAvi(GuiControl& control) {
    if (control.aviPlayback) {
        if (control.aviPlayback->audioSource) {
            Engine::instance().audio().releaseSource(control.aviPlayback->audioSource);
            control.aviPlayback->audioSource=nullptr;
        }
    }
    control.fields["aviPlaying"]="0";
    control.fields["done"]="1";
}

void GuiShared::updateAvi(GuiControl& control) {
#ifdef TORCH_HAVE_FFMPEG
    auto playback=control.aviPlayback;
    if (!playback||GuiShared::field(control,"aviPlaying")!="1"||
        std::chrono::steady_clock::now()<playback->nextFrame) return;
    std::vector<uint8_t> frame;
    if (!playback->decode(frame)) {
        stopAvi(control);
        return;
    }
    control.aviFrameTexture.loadRaw(frame.data(),playback->width,playback->height,4);
    playback->nextFrame=std::chrono::steady_clock::now()+
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(playback->frameInterval));
    const int index=std::max(0,std::atoi(GuiShared::field(control,"aviFrame","0").c_str()));
    control.fields["aviFrame"]=std::to_string(index+1);
#else
    (void)control;
#endif
}

void GuiShared::mouseLock(GuiControl* ctl) { s_mouseCaptured = ctl; }
void GuiShared::deferOverlay(std::function<void()> draw) { s_deferredOverlays.push_back(std::move(draw)); }
void GuiShared::mouseUnlock(GuiControl* ctl) {
    if (s_mouseCaptured == ctl) s_mouseCaptured = nullptr;
}

void GuiShared::setCanvasCursor(const std::string& cursor) {
    if (Engine::instance().hasGuiRenderer()) Engine::instance().guiRenderer().setDefaultCursor(cursor);
}

Font* GuiShared::profileFont(const std::string& profile) { return getProfileFont(getProfile(profile)); }

Font* GuiShared::font(const std::string& face, int size) {
    Font* f = Engine::instance().renderer().getFont(face.c_str(), size);
    return f ? f : Engine::instance().renderer().getFont();
}

// dglDrawTextN with GuiControlProfile::mFontColors: colour bytes 0x2-0x8,
// 0xb, 0xc and 0xe select colours 0-9, 0xf returns to colour 0 and
// 0x10/0x11 push/pop the current colour. Other bytes below 0x20 draw nothing.
static int drawTextColorIndex(unsigned char b) {
    static const int remap[15] = {-1, -1, 0, 1, 2, 3, 4, 5, 6, -1, -1, 7, 8, -1, 9};
    return b < 15 ? remap[b] : -1;
}

static std::string stripTextColorBytes(const std::string& text) {
    std::string plain;
    plain.reserve(text.size());
    for (unsigned char c : text)
        if (c >= 32) plain += (char)c;
    return plain;
}

static void drawTextN(Font* font, const std::string& text, float x, float y,
                      const ColorF colors[10]) {
    if (!font) return;
    ColorF current = colors[0], pushed = colors[0];
    std::string run;
    auto flush = [&]() {
        if (run.empty()) return;
        font->render(run.c_str(), x, y, current);
        x += font->measure(run.c_str()).x;
        run.clear();
    };
    for (unsigned char c : text) {
        const int index = drawTextColorIndex(c);
        if (index >= 0) { flush(); current = colors[index]; }
        else if (c == 15) { flush(); current = colors[0]; }
        else if (c == 16) pushed = current;
        else if (c == 17) { flush(); current = pushed; }
        else if (c >= 32) run += (char)c;
    }
    flush();
}

static void profileFontColors(ScriptObject* prof, ColorF out[10]) {
    static const char* named[4] = {"fontColor", "fontColorHL", "fontColorNA", "fontColorSEL"};
    for (int k = 0; k < 10; ++k) {
        out[k] = {0, 0, 0, 1};
        if (!prof) continue;
        auto it = prof->fields.find("fontColors[" + std::to_string(k) + "]");
        if (it == prof->fields.end() && k < 4) it = prof->fields.find(named[k]);
        if (it != prof->fields.end()) parseColor(it->second.toString(), out[k]);
    }
}

ColorF GuiShared::profileFontColor(const std::string& profile, int index) {
    ColorF color{0, 0, 0, 1};
    ScriptObject* prof = getProfile(profile);
    if (!prof || index < 0 || index > 9) return color;
    static const char* named[4] = {"fontColor", "fontColorHL", "fontColorNA", "fontColorSEL"};
    auto it = prof->fields.find("fontColors[" + std::to_string(index) + "]");
    if (it == prof->fields.end() && index < 4) it = prof->fields.find(named[index]);
    if (it != prof->fields.end()) parseColor(it->second.toString(), color);
    return color;
}

void GuiShared::canvasToWindow(float x, float y, float w, float h, int out[4]) {
    guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight, x, y, w, h, out[0], out[1], out[2], out[3]);
}

std::vector<std::array<int, 4>> GuiShared::createBitmapArray(Texture* tex, int numStates, int numBitmaps) {
    std::vector<std::array<int, 4>> rects;
    if (!tex || !tex->loaded || tex->width <= 0 || tex->height <= 0) return rects;
    const int w = tex->width, h = tex->height;
    std::vector<uint8_t> px((size_t)w * h * 4);
    glBindTexture(GL_TEXTURE_2D, tex->id);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    auto color = [&](int x, int y) {
        const uint8_t* p = &px[((size_t)y * w + x) * 4];
        return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    };
    const uint32_t sep = color(0, 0);
    int yOffset = 0;
    rects.resize((size_t)numStates * numBitmaps);
    for (int i = 0; i < numBitmaps; ++i) {
        if (yOffset >= h) return {};
        int bmpWidth = 0;
        for (; bmpWidth < w; bmpWidth++)
            if (color(bmpWidth, yOffset) != sep) break;
        yOffset += 1;
        int bmpHeight = 0;
        for (; bmpHeight + yOffset < h; bmpHeight++)
            if (color(0, bmpHeight + yOffset) == sep) break;
        for (int j = 0; j < numStates; ++j) {
            rects[(size_t)numStates * i + j] = {j * bmpWidth + 1, yOffset + 1, bmpWidth - 2, bmpHeight - 2};
            if (j * bmpWidth + bmpWidth > w + 1) return {};
        }
        yOffset += bmpHeight;
    }
    if (yOffset > h + 1) return {};
    return rects;
}

void GuiShared::canvasPosition(const GuiControl& ctl, float& x, float& y) {
    x = ctl.posX;
    y = ctl.posY;
    for (auto* p = ctl.parent; p && p->className != "GuiCanvas"; p = p->parent) {
        x += p->posX;
        y += p->posY;
    }
}

std::string GuiShared::field(const GuiControl& ctl, const char* name, const std::string& fallback) {
    if (ScriptObject* object = ctl.name.empty() ? nullptr : ScriptEngine::instance().findObject(ctl.name.c_str())) {
        auto it = object->fields.find(name);
        if (it != object->fields.end()) return it->second.toString();
    }
    auto it = ctl.fields.find(name);
    return it == ctl.fields.end() ? fallback : it->second;
}

// Shell texture cache - resolve only the original bitmap resources.
static Texture* getShellTex(Renderer& r, const char* name) {
    std::string base = std::string("textures/gui/") + name;
    auto tryExt = [&](const std::string& ext) -> Texture* {
        std::string stem = base.substr(0, base.rfind('.'));
        std::string p = stem + ext;
        Texture* t = r.loadTexture(p.c_str());
        if (!t) {
            std::string alt = p;
            auto sl = alt.rfind('/');
            if (sl != std::string::npos && sl + 1 < alt.size()) {
                alt[sl + 1] = (char)toupper(alt[sl + 1]);
                t = r.loadTexture(alt.c_str());
                if (!t) { alt[sl + 1] = (char)tolower(alt[sl + 1]); t = r.loadTexture(alt.c_str()); }
            }
        }
        return t;
    };
    Texture* t = tryExt(".bm8");
    if (!t) t = tryExt(".png");
    return t;
}

// Bitmap array cell cache: detect cells from texture by scanning separator color
static std::unordered_map<uint32_t, std::vector<BmpCell>> g_cellCache;

// ---------------------------------------------------------------------------
// Faithful port of Tribes 2's GuiControl::createBitmapArray (T2 guiControl.cc)
// for shell skins like shll_button / shll_entryfield:
//   - separator color is pixel(0,0) (transparent magenta in T2 skins),
//     compared across all four RGBA channels
//   - bitmap PIECES are horizontal bands separated by separator lines down
//     column 0; the column pitch comes from the first non-separator pixel on
//     each band's top row
//   - button STATES are the columns at x = j*pitch
//   - cells are inset 1px on every side to drop separator pixels
// Layout: cells[piece * numStates + state]
struct T2Cell { int x, y, w, h; };
static std::unordered_map<uint32_t, std::vector<T2Cell>> g_t2ArrayCache;

static const std::vector<T2Cell>& t2BitmapArray(const uint8_t* rgba, int tw, int th, uint32_t texId) {
    auto it = g_t2ArrayCache.find(texId);
    if (it != g_t2ArrayCache.end()) return it->second;
    std::vector<T2Cell> cells;
    const uint8_t* sep = rgba;
    auto isSep = [&](int x, int y) {
        const uint8_t* c = rgba + ((size_t)y * tw + x) * 4;
        return c[0] == sep[0] && c[1] == sep[1] && c[2] == sep[2] && c[3] == sep[3];
    };
    int yofs = 0;
    while (yofs + 1 < th) {
        int bmpWidth = tw;
        for (int x = 0; x < tw; x++) {
            if (!isSep(x, yofs)) { bmpWidth = x; break; }
        }
        yofs += 1;
        int bmpHeight = 0;
        while (yofs + bmpHeight < th && !isSep(0, yofs + bmpHeight)) bmpHeight++;
        if (bmpHeight <= 0 || bmpWidth <= 2) break;
        int numStates = tw / bmpWidth;
        for (int j = 0; j < numStates; j++)
            cells.push_back({j * bmpWidth + 1, yofs + 1, bmpWidth - 2, bmpHeight - 2});
        yofs += bmpHeight;
    }
    Console::instance().printf(LogLevel::Debug, "T2 bitmap array for tex %u: %zu cells", texId, cells.size());
    auto& stored = g_t2ArrayCache[texId] = std::move(cells);
    return stored;
}

static const std::vector<T2Cell>* textureBitmapArray(Texture* tex) {
    if (!tex || !tex->loaded || tex->width <= 0 || tex->height <= 0) return nullptr;
    auto cit = g_t2ArrayCache.find(tex->id);
    if (cit != g_t2ArrayCache.end()) return &cit->second;
    int tw = tex->width, th = tex->height;
    std::vector<uint8_t> pixels((size_t)tw * th * 4);
    glBindTexture(GL_TEXTURE_2D, tex->id);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    return &t2BitmapArray(pixels.data(), tw, th, tex->id);
}

// Load a shell skin (bm8 preferred, png fallback) and return its T2 bitmap array.
static const std::vector<T2Cell>* t2SkinArray(Renderer& r, const char* name, Texture*& outTex) {
    outTex = getShellTex(r, name);
    return textureBitmapArray(outTex);
}

// ---------------------------------------------------------------------------
// Shell scrollbar skins (shll_scroll_vertfield/vertbar/vertbuttons/horz*).
// t2BitmapArray above already derives their cell rects exactly like T2's
// createBitmapArray: PIECES are horizontal bands, STATES are the columns at
// pitch = cells[0].w + 2. These wrappers attach the piece/state counts and
// select cells the way T2's ShellScrollCtrl does (cells[piece * states + state]).
struct ScrollTex {
    uint32_t tex = 0;
    int tw = 0, th = 0;
    int states = 0, pieces = 0;
    const std::vector<T2Cell>* cells = nullptr;
    const T2Cell* cell(int piece, int state) const {
        if (!tex || !cells || piece < 0 || piece >= pieces || state < 0 || state >= states)
            return nullptr;
        return &(*cells)[piece * states + state];
    }
};

static ScrollTex getScrollTex(Renderer& r, const char* name) {
    ScrollTex st;
    Texture* t = nullptr;
    const std::vector<T2Cell>* c = t2SkinArray(r, name, t);
    if (!t || !t->loaded || !c || c->empty()) return st;
    st.tex = t->id; st.tw = t->width; st.th = t->height; st.cells = c;
    int pitch = (*c)[0].w + 2;              // state-column pitch before 1px inset
    st.states = pitch > 0 ? st.tw / pitch : 1;
    st.pieces = st.states > 0 ? (int)c->size() / st.states : 0;
    return st;
}

// Draw one bitmap-array cell stretched into (dx,dy) - (dx+dw, dy+dh).
static void drawT2Cell(Renderer& r, const ScrollTex& st, int piece, int state,
                       float dx, float dy, float dw, float dh) {
    if (dw <= 0 || dh <= 0) return;
    const T2Cell* c = st.cell(piece, state);
    if (!c) return;
    float u0 = (float)c->x / (float)st.tw, v0 = (float)c->y / (float)st.th;
    float u1 = (float)(c->x + c->w) / (float)st.tw, v1 = (float)(c->y + c->h) / (float)st.th;
    r.drawTexturedRectUV({dx, dy, 0}, {dx + dw, dy + dh, 0}, st.tex, u0, v0, u1, v1);
}

static const std::vector<BmpCell>& getBitmapCells(const uint8_t* rgba, int w, int h, uint32_t texId) {
    auto it = g_cellCache.find(texId);
    if (it != g_cellCache.end()) return it->second;
    auto cells = detectBitmapCells(rgba, w, h);
    // If few cells and texture divides evenly by 3, use implicit 3×3 grid per state block
    if (cells.size() <= 3 && w % 3 == 0 && h % 3 == 0) {
        int cw = w / 3, ch = h / 3;
        cells.clear();
        for (int row = 0; row < 3; row++)
            for (int col = 0; col < 3; col++)
                cells.push_back({col * cw, row * ch, cw, ch});
    }
    Console::instance().printf(LogLevel::Debug, "Bitmap cells for tex %u: %zu cells (%dx%d)", texId, cells.size(), w, h);
    for (size_t i = 0; i < cells.size() && i < 36; i++)
        Console::instance().printf(LogLevel::Debug, "  cell[%zu]: %d,%d %dx%d", i, cells[i].x, cells[i].y, cells[i].w, cells[i].h);
    auto& stored = g_cellCache[texId] = std::move(cells);
    return stored;
}

// Load a shell texture and detect its bitmap array cells (for 9-slice rendering)
static Texture* getShellTexWithCells(Renderer& r, const char* name, const std::vector<BmpCell>*& outCells) {
    outCells = nullptr;
    Texture* tex = getShellTex(r, name);
    if (!tex || !tex->loaded) return nullptr;
    // Check cell cache first to avoid expensive glGetTexImage readback
    {
        auto cit = g_cellCache.find(tex->id);
        if (cit != g_cellCache.end()) { outCells = &cit->second; return tex; }
    }
    int tw = tex->width, th = tex->height;
    std::vector<uint8_t> pixels(tw * th * 4);
    glBindTexture(GL_TEXTURE_2D, tex->id);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    outCells = &getBitmapCells(pixels.data(), tw, th, tex->id);
    return tex;
}

// Draw an arbitrary sub-region of a texture into a destination rect.
static void drawTexRegion(Renderer& r, Texture* tex, float sx, float sy, float sw, float sh,
                          float dx, float dy, float dw, float dh,
                          const ColorF* tint = nullptr) {
    if (!tex || !tex->loaded || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    r.drawTexturedRectUV({dx, dy, 0}, {dx + dw, dy + dh, 0}, tex->id,
        sx / tex->width, sy / tex->height, (sx + sw) / tex->width, (sy + sh) / tex->height, tint);
}

// Compose a 9-piece shell skin from separate files under textures/gui/
// (<base>_TL.png .. <base>_BR.png). Returns false if pieces are missing so
// the caller can fall back to flat fills.
static bool drawShellNinePatch(Renderer& r, const std::string& base,
                               float x, float y, float w, float h) {
    auto ld = [&](const char* suf) -> Texture* {
        return r.loadTexture(("textures/gui/" + base + suf + ".png").c_str());
    };
    Texture* tl = ld("_TL");
    if (!tl || !tl->loaded) return false;
    Texture* tm = ld("_TM"); Texture* tr = ld("_TR");
    Texture* ml = ld("_ML"); Texture* mm = ld("_MM"); Texture* mr = ld("_MR");
    Texture* bl = ld("_BL"); Texture* bm = ld("_BM"); Texture* br = ld("_BR");
    if (!tm || !tr || !ml || !mm || !mr || !bl || !bm || !br ||
        !tm->loaded || !tr->loaded || !ml->loaded || !mm->loaded ||
        !mr->loaded || !bl->loaded || !bm->loaded || !br->loaded) return false;
    float ps = tl->width;
    if (ps > w * 0.5f) ps = w * 0.5f;
    if (ps > h * 0.5f) ps = h * 0.5f;
    float iw = w - 2 * ps, ih = h - 2 * ps;
    drawTexRegion(r, tl, 0, 0, (float)tl->width, (float)tl->height, x, y, ps, ps);
    drawTexRegion(r, tr, 0, 0, (float)tr->width, (float)tr->height, x + w - ps, y, ps, ps);
    drawTexRegion(r, bl, 0, 0, (float)bl->width, (float)bl->height, x, y + h - ps, ps, ps);
    drawTexRegion(r, br, 0, 0, (float)br->width, (float)br->height, x + w - ps, y + h - ps, ps, ps);
    if (iw > 0) {
        drawTexRegion(r, tm, 0, 0, (float)tm->width, (float)tm->height, x + ps, y, iw, ps);
        drawTexRegion(r, bm, 0, 0, (float)bm->width, (float)bm->height, x + ps, y + h - ps, iw, ps);
        drawTexRegion(r, mm, 0, 0, (float)mm->width, (float)mm->height, x + ps, y + ps, iw, ih);
    }
    if (ih > 0) {
        drawTexRegion(r, ml, 0, 0, (float)ml->width, (float)ml->height, x, y + ps, ps, ih);
        drawTexRegion(r, mr, 0, 0, (float)mr->width, (float)mr->height, x + w - ps, y + ps, ps, ih);
    }
    return true;
}

// Forward declaration with clip support
static void renderControlRec(GuiRenderer* gr, GuiControl* ctl, GuiControl* canvas,
    float scrollOfsX, float scrollOfsY, const ClipRect* clip);

// A text list's row height and header: a ShellFancyArray (headerBitmap
// with columns) has a 16px header and rows of its rowHeight; a plain list
// has font-height rows. Drawing, clicks and the scroll extent share these.
static float textListRowHeight(const GuiControl& ctl, float* headerH = nullptr) {
    auto* font = Engine::instance().hasRenderer() ? Engine::instance().renderer().getFont() : nullptr;
    float lineH = font ? font->charHeight + 2 : 14;
    float header = 0;
    if (!GuiShared::field(ctl, "headerBitmap").empty() &&
        (!ctl.listColumns.empty() || ctl.className == "GuiServerBrowser")) {
        header = 16.0f;
        const std::string rowHeight = GuiShared::field(ctl, "rowHeight");
        if (!rowHeight.empty() && atof(rowHeight.c_str()) > 0) lineH = (float)atof(rowHeight.c_str());
    }
    if (headerH) *headerH = header;
    return lineH;
}

float GuiRenderer::textListRowHeightForControl(const GuiControl* ctl) {
    return ctl ? textListRowHeight(*ctl) : 14.0f;
}

// LobbyMessageScroll.scrollToBottom() sets scrollY to zero. The in-game
// chat HUD instead pages by moving its message vector directly.
static bool isLobbyChatScroll(const GuiControl* ctl) {
    return ctl && ctl->name == "LobbyMessageScroll";
}

static void computeContentExtent(GuiControl* ctl) {
    float maxX = 0, maxY = 0;
    auto* font = Engine::instance().renderer().getFont();
    float textListLineH = font ? font->charHeight + 2 : 14;
    // T2 sizes the scroll region from DIRECT children only (a content control
    // carries its own extent). Do not recurse through a nested GuiScrollCtrl —
    // that would let a distant (e.g. 840-wide decor) child blow up sibling
    // scrollbars. The exceptions, handled below:
    //   - A content wrapper (GuiScrollContentCtrl / VirtualScrollContentCtrl)
    //     is a layout scaffold: its own extent is not the real content size
    //     (e.g. a fixed 210x239 around a mission list that grows with rows).
    //     Measure its DIRECT children instead so the wrapper's scrollbar
    //     reflects the actual list rows / wide content inside.
    //   - A GuiConsole is line-driven, not extent-driven, so log lines size
    //     the scrollbar (the console's own height would otherwise be 0).
    //     Its width stays clamped to the viewport so long lines can't create
    //     a bogus horizontal scroll.
    std::function<void(GuiControl*, float&, float&, bool&)> measure =
        [&](GuiControl* n, float& w, float& h, bool& hasConsole) {
        w = n->extentX;
        h = n->extentY;
        hasConsole = false;
        if (n->className == "GuiScrollContentCtrl" || n->className == "VirtualScrollContentCtrl") {
            // Content wrapper: its declared extent is a starting viewport, not
            // content — union sizes of its direct children (relative positions
            // are child coords re-anchored by the caller's posX/posY).
            float cw = 0, ch = 0;
            for (auto* gc : n->children) {
                float gw, gh; bool gCon = false;
                measure(gc, gw, gh, gCon);
                if (gCon) hasConsole = true;
                if (gc->posX + gw > cw) cw = gc->posX + gw;
                // The lobby offsets the vector to show the newest messages.
                // Measure its full height, including the scroll frame insets.
                if (isLobbyChatScroll(ctl) && gc->className == "GuiMessageVectorCtrl")
                    ch = std::max(ch, gh + ctl->extentY - n->extentY - n->posY);
                else if (gc->posY + gh > ch) ch = gc->posY + gh;
            }
            if (cw > w) w = cw;
            if (ch > h) h = ch;
        } else if (n->className.find("Console") != std::string::npos) {
            hasConsole = true;
            float linesH = (float)Console::instance().getLog().size() * 12.0f;
            if (linesH > h) h = linesH;
            size_t maxLen = 0;
            for (auto& ln : Console::instance().getLog())
                if (ln.size() > maxLen) maxLen = ln.size();
            float srcW = (float)maxLen * 10.0f;
            if (srcW > w) w = srcW;
        } else if (n->className == "GuiListBoxCtrl" || n->className == "GuiTextListCtrl") {
            float listHeader = 0;
            const float listLineH = textListRowHeight(*n, &listHeader);
            float listH = listHeader + (float)n->listRows.size() * listLineH;
            if (listH > h) h = listH;
            if (n->contentW > w) w = n->contentW;
        } else if (n->className == "GuiMLTextCtrl") {
            int lines = 1;
            auto vectorIt = n->fields.find("messageVector");
            if (vectorIt != n->fields.end()) {
                if (auto* vector = ScriptEngine::instance().findObject(vectorIt->second.c_str()))
                    lines = std::max(1, vector->internals["__lineCount"].toInt());
            } else {
                lines = 1 + (int)std::count(n->text.begin(), n->text.end(), '\n');
            }
            const float textH = lines * textListLineH;
            if (textH > h) h = textH;
        }
    };
    for (auto* c : ctl->children) {
        float cw, ch; bool cCon = false;
        measure(c, cw, ch, cCon);
        if (cCon) {
            // A console (or a subtree containing one) is line-driven and
            // scrolls vertically only: clamp the width contribution to the
            // viewport so long lines can't create a bogus horizontal scroll.
            cw = ctl->extentX;
            if (c->posX + cw > maxX) maxX = c->posX + cw;
        } else {
            if (c->posX + cw > maxX) maxX = c->posX + cw;
        }
        float cy = c->posY + ch;
        if (cy > maxY) maxY = cy;
    }
    ctl->contentH = maxY;
    ctl->contentW = maxX;
}

// Shared ShellLaunchMenu popup geometry — input hit-testing MUST match
// drawLaunchPopupList exactly or clicks land on the wrong items.
void GuiRenderer::launchPopupGeometry(const GuiControl* lm, float x, float y,
                                      float& popX, float& popY, float& popW, float& popH, float& lineH) {
    auto* font = Engine::instance().renderer().getFont();
    // Retail: 20px rows (separators take a row too) packed ~56px above the
    // button, inside a strip that spans the button's width from the left edge.
    lineH = 20.0f;
    float maxTextW = 0;
    if (font)
        for (auto& item : lm->menuItems)
            maxTextW = std::max(maxTextW, font->measure(item.text.c_str()).x);
    popW = std::max(lm->extentX, maxTextW + 20.0f);
    popH = lineH * (float)lm->menuItems.size() + 2.0f;
    popX = x - lm->posX;
    popY = y - popH - 56.0f;
}

// Tab layout knobs live on the script object (GameGui.gui /
// LaunchToolbarDlg.gui): tabs are FIXED width (maxTabWidth) separated by
// tabSpacing — they are never sized to their text.
void GuiRenderer::tabLayoutParams(const GuiControl* grp, float& maxTabW, float& tabSpacing) {
    maxTabW = 150.f; tabSpacing = 2.f;
    if (!grp) return;
    if (ScriptObject* so = grp->scriptObject()) {
        auto mtw = so->fields.find("maxTabWidth");
        if (mtw != so->fields.end()) maxTabW = (float)mtw->second.toDouble();
        auto tsp = so->fields.find("tabSpacing");
        if (tsp != so->fields.end()) tabSpacing = (float)tsp->second.toDouble();
    }
}

// Launch-toolbar tabs use the lnch_Tab-family skin: a 54xN (N%3==0, not the
// 32-pitch band grid) atlas. Those buttons render compact — sized to their
// label plus the state-dot zone — instead of full maxTabWidth.
static Texture* loadGuiTexLoose(const std::string& base) {
    return t2Bitmap(Engine::instance().renderer(), base);
}

bool GuiRenderer::launchStyleTabs(const GuiControl* grp) {
    if (!grp) return false;
    for (auto& t : grp->tabs) {
        if (t.text.empty()) continue;
        std::string base;
        auto sit = grp->tabSets.find(t.set);
        if (sit != grp->tabSets.end() && !sit->second.empty()) base = sit->second;
        if (base.empty()) {
            ScriptObject* prof = getProfile(grp->profileName);
            if (!prof) return false;
            auto bi = prof->fields.find("bitmapBase");
            if (bi == prof->fields.end()) return false;
            base = bi->second.toString();
        }
        if (base.empty()) return false;
        Texture* tex = loadGuiTexLoose(base);
        if (!tex) return false;
        int h = tex->height, w = tex->width;
        bool bandGrid = (w % 3 == 0) && h >= 96 && (h % 32 == 0);
        return w == 54 && (h % 3 == 0) && !bandGrid;
    }
    return false;
}

float GuiRenderer::launchTabWidth(const GuiControl*, int, float maxTabW) {
    // Retail (LaunchToolbarDlg: maxTabWidth=160, stretchToFit=0) draws every
    // lnch_Tab button at the full maxTabWidth, never sized to its label.
    return maxTabW;
}

// LAUNCH sidebar popup list — renders ABOVE the button (ShellLaunchMenu).
// Called from the top-most post pass in GuiRenderer::render().
static void drawLaunchPopupList(Renderer& r, GuiControl* ctl, float x, float y) {
    auto* font = getProfileFont(getProfile(ctl->profileName));
    float popX, popY, popW, popH, lineH;
    GuiRenderer::launchPopupGeometry(ctl, x, y, popX, popY, popW, popH, lineH);
    // Retail opens a full-height strip from the top of the screen down to the
    // button and dims everything else (the LAUNCH button stays lit).
    GuiControl* root = ctl;
    float rootX = x, rootY = y;
    for (; root->parent; root = root->parent) { rootX -= root->posX; rootY -= root->posY; }
    const float rootW = root->extentX, rootH = root->extentY;
    const ColorF dim{0, 0, 0, 0.62f};
    const float btnR = x + ctl->extentX, btnB = y + ctl->extentY;
    r.drawRectFill({rootX, rootY, 0}, {rootX + rootW, y, 0}, dim);                    // above
    r.drawRectFill({btnR, y, 0}, {rootX + rootW, btnB, 0}, dim);                      // right of button
    r.drawRectFill({rootX, btnB, 0}, {rootX + rootW, rootY + rootH, 0}, dim);         // below
    const float stripX = popX, stripW = popW;
    // Strip: retail paints it a flat, opaque teal (sampled ~#04535E top to
    // bottom); the dimmed screen shows only around it.
    r.drawRectFill({stripX, rootY, 0}, {stripX + stripW, y, 0}, {4 / 255.f, 83 / 255.f, 93 / 255.f, 1.0f});
    ColorF edge{0x14 / 255.f, 0x5A / 255.f, 0x4B / 255.f, 1};
    Texture* rolTex = getShellTex(r, "shll_bar_rol.png");
    Texture* sepTex = getShellTex(r, "shll_launch_sep.png");
    float iy = popY + 1;
    for (size_t ii = 0; ii < ctl->menuItems.size(); ii++) {
        auto& item = ctl->menuItems[ii];
        if (item.isSeparator) {
            if (sepTex && sepTex->loaded)
                drawTexRegion(r, sepTex, 0, 0, (float)sepTex->width, (float)sepTex->height,
                              popX + 3, iy + lineH * 0.5f - 1, popW - 6, 2);
            else
                r.drawRectFill({popX + 3, iy + lineH * 0.5f, 0}, {popX + popW - 3, iy + lineH * 0.5f + 1, 0}, edge);
        } else {
            bool hovered = ((int)ii == ctl->hoveredItem);
            if (hovered) {
                // shll_bar_rol: the game's own hover bar (2x16 cyan strip)
                if (rolTex && rolTex->loaded)
                    drawTexRegion(r, rolTex, 0, 0, (float)rolTex->width, (float)rolTex->height,
                                  popX + 2, iy, popW - 4, lineH);
                else
                    r.drawRectFill({popX + 2, iy, 0}, {popX + popW - 2, iy + lineH, 0}, {0.26f, 0.65f, 0.71f, 0.85f});
            }
            if (font && !item.text.empty()) {
                // The menu's profile fontColor, fontColorHL while hovered.
                const ColorF ic = GuiShared::profileFontColor(ctl->profileName, 0);
                const ColorF hc = GuiShared::profileFontColor(ctl->profileName, 1);
                font->render(item.text.c_str(), popX + 10,
                             iy + (lineH - (float)font->charHeight) * 0.5f,
                             hovered ? hc : ic, 1.0f);
            }
        }
        iy += lineH;
    }
}

// ShellSliderCtrl with usePlusMinus: "LOW" and "HIGH" labels sit at the ends
// of the track and select the extreme value when clicked.
static float sliderEndLabelWidth(GuiControl* ctl, const char* text) {
    Font* f = getProfileFont(getProfile(ctl->profileName));
    return f ? f->measure(text).x + 6.0f : 30.0f;
}

static GuiContextPopupRect popupDropdownGeometry(GuiControl* ctl,float x,float y) {
    const int rows = (int)ctl->menuItems.size();
    if (scriptClassOf(ctl) != "GuiCommanderMapPopupMenu")
        return {x,y+ctl->extentY,ctl->extentX,20.0f,rows};
    // Retail creates the context popup with zero authored extent: its list
    // computes natural width from the commands (rather than a button).
    Font* font = getProfileFont(getProfile(ctl->profileName));
    float width = 92.0f;
    for (const auto& item : ctl->menuItems)
        width = std::max(width,(font ? font->measure(item.text.c_str()).x : 8.0f*item.text.size())+20.0f);
    const GuiControl* root = Engine::instance().guiRenderer().getCanvas();
    return guiContextPopupRect(x,y,width,20.0f,rows,root && root->extentX > 0 ? root->extentX : 640.0f,
                               root && root->extentY > 0 ? root->extentY : 480.0f);
}

// GuiPopUpMenuCtrl dropdown list — renders BELOW the control.
// Called from the top-most post pass in GuiRenderer::render().
static void drawPopupDropdownList(Renderer& r, GuiControl* ctl, float x, float y) {
    auto* listProfile = getProfile(ctl->profileName);
    auto* font = listProfile ? getProfileFont(listProfile) : r.getFont();
    const auto box = popupDropdownGeometry(ctl,x,y);
    const float popX = box.x, popY = box.y, popW = box.width, lineH = box.rowHeight;
    const float popH = lineH * box.rows;
    // Background
    r.drawRectFill({popX, popY, 0}, {popX + popW, popY + popH, 0}, {0.12f, 0.13f, 0.18f, 0.97f});
    // Border
    r.drawRectFill({popX, popY, 0}, {popX + popW, popY + 1, 0}, {0.4f, 0.5f, 0.7f, 1});
    r.drawRectFill({popX, popY + popH - 1, 0}, {popX + popW, popY + popH, 0}, {0.4f, 0.5f, 0.7f, 1});
    r.drawRectFill({popX, popY, 0}, {popX + 1, popY + popH, 0}, {0.4f, 0.5f, 0.7f, 1});
    r.drawRectFill({popX + popW - 1, popY, 0}, {popX + popW, popY + popH, 0}, {0.4f, 0.5f, 0.7f, 1});
    // T2 pulldown bar art behind hovered / selected rows
    Texture* rolTex = getShellTex(r, "shll_pulldownbar_rol.png");
    Texture* actTex = getShellTex(r, "shll_pulldownbar_act.png");
    int itemIdx = 0;
    float iy = popY;
    for (auto& item : ctl->menuItems) {
        if (item.isSeparator) {
            r.drawRectFill({popX + 4, iy + lineH*0.5f, 0}, {popX + popW - 4, iy + lineH*0.5f + 1, 0}, {0.4f,0.4f,0.5f,0.8f});
        } else {
            bool hovered = (itemIdx == ctl->hoveredItem);
            bool sel = (item.text == ctl->text);
            Texture* barTex = hovered ? rolTex : (sel ? actTex : nullptr);
            if (barTex && barTex->loaded && !hovered)
                drawTexRegion(r, barTex, 0, 0, (float)barTex->width, (float)barTex->height,
                              popX + 3, iy + 2, popW - 6, lineH - 4);
            else if (hovered && rolTex && rolTex->loaded)
                drawTexRegion(r, rolTex, 0, 0, (float)rolTex->width, (float)rolTex->height,
                              popX + 3, iy + 2, popW - 6, lineH - 4);
            else if (hovered)
                r.drawRectFill({popX + 2, iy, 0}, {popX + popW - 2, iy + lineH, 0}, {0.32f, 0.42f, 0.6f, 1});
            if (font) {
                ColorF ic = sel ? ColorF{0.3f,0.5f,0.8f,0.9f} : ColorF{0.85f,0.92f,1,1};
                if (item.scheme) {
                    const char* state=hovered?"HL":(sel?"SEL":"");
                    const std::string key=std::string("schemeColor")+state+std::to_string(item.scheme);
                    auto color=ctl->fields.find(key);
                    if (color!=ctl->fields.end()) parseColor(color->second,ic);
                }
                font->render(item.text.c_str(), popX + 6, iy + (lineH - (float)font->charHeight) * 0.5f, ic, 1.0f);
            }
        }
        iy += lineH;
        itemIdx++;
    }
}

static std::pair<float, float> guiControlLocalPosition(const GuiControl* ctl) {
    if (!ctl) return {0.0f, 0.0f};
    // Positions are parent-relative; horizSizing/vertSizing only change
    // them when the parent is resized (GuiControl::parentResized).
    return {ctl->posX, ctl->posY};
}

static std::pair<float, float> guiControlAbsolutePosition(const GuiControl* ctl,
                                                            const GuiControl* canvas) {
    if (!ctl) return {0.0f, 0.0f};
    auto [x, y] = guiControlLocalPosition(ctl);
    for (const GuiControl* parent = ctl->parent;
         parent && parent != canvas; parent = parent->parent) {
        auto [parentX, parentY] = guiControlLocalPosition(parent);
        x += parentX;
        y += parentY;
    }
    return {x, y};
}

// ShellFancyArray header: each column is a tab cut from the header bitmap
// array (3 state columns x left cap / middle / right cap rows; the normal
// tab's art is 16px tall, 6px below its cell top), labelled in the header
// font -- an icon column's label is a bitmap name. Returns the header height.
// Server browser columns: keep sbColumns (rows) and listColumns (header, min/max) in
// step, and make the columns span the whole pane. Spare width goes to columns
// below their max (weighted by width) and the rest to the last column; a
// shortfall shrinks columns toward their minimum.
static void setServerBrowserColumnWidth(GuiControl& ctl, size_t i, float w) {
    if (i < ctl.sbColumns.size()) ctl.sbColumns[i].width = w;
    if (i < ctl.listColumns.size()) ctl.listColumns[i].width = w;
}

static void fitServerBrowserColumns(GuiControl& ctl, float availW) {
    const size_t n = std::min(ctl.sbColumns.size(), ctl.listColumns.size());
    if (n == 0 || availW <= 0) return;
    float sum = 0;
    for (size_t i = 0; i < n; ++i) sum += ctl.sbColumns[i].width;
    float delta = availW - sum;
    if (std::fabs(delta) < 0.5f) return;
    for (int pass = 0; pass < 4 && std::fabs(delta) >= 0.5f; ++pass) {
        float weight = 0;
        std::vector<float> room(n, 0.0f);
        for (size_t i = 0; i < n; ++i) {
            const auto& lc = ctl.listColumns[i];
            const float w = ctl.sbColumns[i].width;
            room[i] = delta > 0 ? (lc.maxWidth > 0 ? std::max(0.0f, lc.maxWidth - w) : 0.0f)
                                : std::max(0.0f, w - std::max(lc.minWidth, 2.0f));
            if (room[i] > 0) weight += w;
        }
        if (weight <= 0) break;
        float used = 0;
        for (size_t i = 0; i < n; ++i) {
            if (room[i] <= 0) continue;
            const float share = std::min(room[i], std::fabs(delta) * ctl.sbColumns[i].width / weight);
            const float signedShare = delta > 0 ? share : -share;
            setServerBrowserColumnWidth(ctl, i, ctl.sbColumns[i].width + signedShare);
            used += signedShare;
        }
        delta -= used;
    }
    if (delta > 0.5f) setServerBrowserColumnWidth(ctl, n - 1, ctl.sbColumns[n - 1].width + delta);
}

// Drag the right edge of column `col` to `newW`; the columns to its right give or
// take the difference so the total stays the pane width.
static void resizeServerBrowserColumn(GuiControl& ctl, size_t col, float newW) {
    const size_t n = std::min(ctl.sbColumns.size(), ctl.listColumns.size());
    if (col + 1 >= n) return;
    const auto& lc = ctl.listColumns[col];
    newW = std::max(newW, std::max(lc.minWidth, 2.0f));
    if (lc.maxWidth > 0) newW = std::min(newW, lc.maxWidth);
    float d = newW - ctl.sbColumns[col].width;
    if (d > 0) {
        float avail = 0;
        for (size_t i = col + 1; i < n; ++i)
            avail += std::max(0.0f, ctl.sbColumns[i].width - std::max(ctl.listColumns[i].minWidth, 2.0f));
        d = std::min(d, avail);
        float need = d;
        for (size_t i = col + 1; i < n && need > 0; ++i) {
            const float give = std::min(need, std::max(0.0f, ctl.sbColumns[i].width - std::max(ctl.listColumns[i].minWidth, 2.0f)));
            setServerBrowserColumnWidth(ctl, i, ctl.sbColumns[i].width - give);
            need -= give;
        }
    } else if (d < 0) {
        // Freed width goes to the last column, which has no maximum: when the pane is
        // wider than the columns' maximums every column sits at its max, so the
        // neighbour could not take it and the drag would do nothing.
        setServerBrowserColumnWidth(ctl, n - 1, ctl.sbColumns[n - 1].width - d);
    }
    setServerBrowserColumnWidth(ctl, col, ctl.sbColumns[col].width + d);
}

static float drawFancyArrayHeader(Renderer& r, const GuiControl& ctl, const std::string& bitmap,
                                  float x, float y) {
    constexpr float headerH = 16.0f, artTop = 6.0f;
    Texture* tex = t2Bitmap(r, bitmap);
    Font* headerFont = nullptr;
    {
        const std::string type = GuiShared::field(ctl, "headerFontType");
        const std::string size = GuiShared::field(ctl, "headerFontSize");
        if (!type.empty()) headerFont = r.getFont(type.c_str(), std::max(1, atoi(size.c_str())));
        if (!headerFont) headerFont = r.getFont();
    }
    ColorF headerColor{8 / 255.f, 19 / 255.f, 6 / 255.f, 1};
    {
        int cr = 0, cg = 0, cb = 0, ca = 255;
        const std::string color = GuiShared::field(ctl, "headerFontColor");
        if (std::sscanf(color.c_str(), "%d %d %d %d", &cr, &cg, &cb, &ca) >= 3)
            headerColor = {cr / 255.f, cg / 255.f, cb / 255.f, ca / 255.f};
    }
    const float cellW = tex && tex->loaded ? tex->width / 3.0f : 0;
    const float cellH = tex && tex->loaded ? tex->height / 3.0f : 0;
    const float cap = cellW * 0.5f;
    float columnX = x;
    for (const auto& column : ctl.listColumns) {
        const float width = column.width > 0 ? column.width : ctl.extentX - (columnX - x);
        if (columnX >= x + ctl.extentX) break;
        if (tex && tex->loaded && width > 2 * cap) {
            const float top = y - artTop;
            drawTexRegion(r, tex, 0, 0, cellW, cellH, columnX - cap, top, cellW, cellH);
            drawTexRegion(r, tex, 0, cellH, cellW, cellH, columnX + cap, top, width - 2 * cap, cellH);
            drawTexRegion(r, tex, 0, 2 * cellH, cellW, cellH, columnX + width - cap, top, cellW, cellH);
        }
        if (column.format.find("icon") != std::string::npos) {
            if (Texture* icon = column.name.empty() ? nullptr : t2Bitmap(r, "gui/" + column.name); icon && icon->loaded)
                drawTexRegion(r, icon, 0, 0, (float)icon->width, (float)icon->height,
                              columnX + (width - icon->width) * 0.5f, y + (headerH - icon->height) * 0.5f,
                              (float)icon->width, (float)icon->height);
        } else if (headerFont && !column.name.empty()) {
            const float textW = headerFont->measure(column.name.c_str()).x;
            float textX = columnX + 6;
            if (column.format.find("center") != std::string::npos) textX = columnX + (width - textW) * 0.5f;
            headerFont->render(column.name.c_str(), textX, y + (headerH - headerFont->charHeight) * 0.5f,
                               headerColor, 1.0f);
        }
        columnX += width;
    }
    return headerH;
}

// True when the pointer is within a few pixels of a resizable column edge in a visible server
// browser's header, or such a resize drag is in progress.
static bool serverBrowserResizeCursorActive(GuiControl* canvas, int mx, int my) {
    std::function<bool(GuiControl*)> visit = [&](GuiControl* ctl) -> bool {
        if (!ctl || !ctl->visible) return false;
        if (ctl->className == "GuiServerBrowser") {
            if (ctl->sbResizeCol >= 0) return true;
            const auto [ax, ay] = guiControlAbsolutePosition(ctl, canvas);
            float headerH = 0;
            textListRowHeight(*ctl, &headerH);
            if (headerH == 0) headerH = 20;
            if ((float)my >= ay && (float)my < ay + headerH) {
                float ex = ax;
                const size_t nc = std::min(ctl->sbColumns.size(), ctl->listColumns.size());
                for (size_t ci = 0; ci + 1 < nc; ci++) {
                    ex += ctl->sbColumns[ci].width;
                    if (std::fabs((float)mx - ex) <= 3.0f) return true;
                }
            }
        }
        for (GuiControl* child : ctl->children)
            if (visit(child)) return true;
        return false;
    };
    return visit(canvas);
}

void GuiRenderer::renderControl(GuiControl* ctl) {
    renderControlRec(this, ctl, canvas, 0, 0, nullptr);
}

// The opaque bounds (x, y, w, h) of each of a toggle bitmap's five equal
// rows, read from the texture's alpha once.
static const std::array<std::array<int, 4>, 5>& toggleBitmapCells(Texture* tex) {
    static std::unordered_map<uint32_t, std::array<std::array<int, 4>, 5>> cache;
    auto found = cache.find(tex->id);
    if (found != cache.end()) return found->second;
    std::array<std::array<int, 4>, 5> cells{};
    const int w = tex->width, h = tex->height, rowH = h / 5;
    std::vector<uint8_t> px((size_t)w * h * 4);
    glBindTexture(GL_TEXTURE_2D, tex->id);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    for (int row = 0; row < 5; ++row) {
        int x0 = w, y0 = rowH, x1 = -1, y1 = -1;
        for (int yy = 0; yy < rowH; ++yy)
            for (int xx = 0; xx < w; ++xx)
                if (px[((size_t)(row * rowH + yy) * w + xx) * 4 + 3] > 25) {
                    x0 = std::min(x0, xx); x1 = std::max(x1, xx);
                    y0 = std::min(y0, yy); y1 = std::max(y1, yy);
                }
        cells[row] = x1 < 0 ? std::array<int, 4>{0, 0, w, rowH}
                            : std::array<int, 4>{x0, y0, x1 - x0 + 1, y1 - y0 + 1};
    }
    return cache.emplace(tex->id, cells).first->second;
}

static std::vector<int> frameSetOffsets(const GuiControl* control, const char* field);

// The field of a server a browser column shows. The stock browser adds its columns by key
// ($BrowserColumnName: 0 Server Name, 3 Ping, 4 Game Type, 5 Mission Name, 6 Rules Set,
// 7 # Players (Bots), 9 IP Address, 10 Version, 11 Visibility), so the key says which field it is;
// a browser built without keyed columns falls back to the column's own name.
static std::string serverBrowserColumnKey(const GuiControl& ctl, size_t index) {
    if (index < ctl.listColumns.size()) {
        switch (ctl.listColumns[index].id) {
            case 0: return "Name";
            case 1: return "Status";
            case 2: return "Favorite";
            case 3: return "Ping";
            case 4: return "Type";
            case 5: return "Map";
            case 6: return "Rules";
            case 7: return "PlayersBots";
            case 8: return "Cpu";
            case 9: return "Address";
            case 10: return "Version";
            case 11: return "Visibility";
            default: return "";
        }
    }
    return index < ctl.sbColumns.size() ? ctl.sbColumns[index].name : std::string();
}

static bool liveObserverHud(Engine& engine) {
    if (!engine.hasGame()) return false;
    const auto& game = engine.game();
    if (!game.isLiveClient() && (game.isDemoPlaying() || !game.activeConnection())) return false;
    if (const auto* control = game.getLiveGhost(game.getControlGhostIndex()))
        return control->className == "Camera";
    // Before the control ghost arrives, the server's HUD mode still tells
    // us which layout to show. Do not let a stale mode hide a player's HUD.
    auto* ts = engine.script().ts();
    return ts && ts->getGlobal("$HudMode").toString() == "Observer";
}

static void renderControlRec(GuiRenderer* gr, GuiControl* ctl, GuiControl* canvas,
    float scrollOfsX, float scrollOfsY, const ClipRect* clip)
{
    if (!ctl || !ctl->visible) return;
    // Torch draws the demo's horizontal compass on the horizon itself
    // (renderHorizonCompass); the script's flat strip would double it.
    if (ctl->name == "HudDemoHorizontalCompass" && horizonCompassEnabled()) return;

    if (ctl->className == "GuiFrameSetCtrl") GuiRenderer::layoutFrameSet(ctl);

    auto& r = Engine::instance().renderer();
    auto* font = r.getFont();

    const auto [localX, localY] = guiControlLocalPosition(ctl);
    float x = localX + scrollOfsX;
    float y = localY + scrollOfsY;

    // Add parent offset (walk up to canvas, excluding scroll ancestor's offset which is in scrollOfs)
    const auto [absoluteX, absoluteY] = guiControlAbsolutePosition(ctl, canvas);
    x = absoluteX + scrollOfsX;
    y = absoluteY + scrollOfsY;


    const std::string& cn = ctl->className;
    if (cn == "GuiCommanderTV") {
        const Point3F a{x, y, 0}, b{x + ctl->extentX, y + ctl->extentY, 0};
        r.drawRectFill(a, b, {0, 0, 0, 1});
        if (uint32_t feed = gr->commanderTvTexture()) {
            // A framebuffer copy has its first row at the bottom.
            r.drawTexturedRectUV(a, b, feed, 0, 1, 1, 0);
        } else if (auto* noise = GuiShared::bitmap(GuiShared::field(*ctl, "staticBitmap"));
                   noise && noise->loaded) {
            const float cell = float((uint32_t)(Timer::now() * 12.0) % 4) * 0.25f;
            r.drawTexturedRectUV(a, b, noise->id, cell, 0, cell + 0.25f, 1);
        }
        if (auto* frame = GuiShared::bitmap(GuiShared::field(*ctl, "frameBitmap"));
            frame && frame->loaded)
            r.drawTexturedRect(a, b, frame->id);
        for (auto* child : ctl->children)
            renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, clip);
        return;
    }
    // GuiTextCtrl::onPreRender: a control bound to a console variable shows
    // its value (a text edit being typed in writes it back instead).
    if (!ctl->variable.empty() && ctl->variable[0] == '$' && ctl != gr->getFocused() &&
        cn != "GuiCheckBoxCtrl" && cn != "GuiRadioCtrl") {
        static const std::string textBase = "GuiTextCtrl";
        if (EngineClasses::isA(scriptClassOf(ctl), textBase))
            if (auto* ts = Engine::instance().script().ts())
                ctl->text = ts->getGlobal(ctl->variable).toString();
    }

    // Corrupt-layout guard: orphaned intro/splash dialogs can carry garbage
    // (negative / astronomic) extents from incomplete script parsing; their
    // fills would smear undefined geometry across the whole canvas.
    if (cn != "GuiCanvas" &&
        (ctl->extentX < 0 || ctl->extentY < 0 ||
         ctl->extentX > 16384 || ctl->extentY > 16384))
        return;


    // An engine GUI class: woken on its first frame up, pre-rendered and
    // rendered through its virtuals, then its children.
    if (!ctl->behavior) ctl->behavior = GuiBehaviors::create(cn);
    if (ctl->behavior) {
        s_behaviorsRendered.insert(ctl);
        if (!ctl->behavior->awake && !ctl->behavior->wakeFailed) {
            ctl->behavior->awake = ctl->behavior->onWake(*ctl);
            ctl->behavior->wakeFailed = !ctl->behavior->awake;
            s_behaviorsAwake.insert(ctl);
        }
        if (!ctl->behavior->awake) return;
        r.flushSpriteBatch();
        ctl->behavior->onPreRender(*ctl);
        ctl->behavior->onRender(*ctl, x, y);
        r.flushSpriteBatch();
        for (auto* child : ctl->children) renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, clip);
        return;
    }

    // For GuiCanvas, just use full screen
    if (cn == "GuiCanvas") {
        // Check if PlayGui (GameTSCtrl) is a child — if so, skip background so 3D scene shows through
        bool has3D = false;
        for (auto* ch : ctl->children)
            if (ch->className == "GameTSCtrl" || EngineClasses::isA(ch->className, "GuiTSCtrl")) { has3D = true; break; }
        if (!has3D)
            r.drawRectFill({0,0,0}, {1024,768,0}, {0.15f,0.15f,0.2f,1});
        for (auto* child : ctl->children) renderControlRec(gr, child, canvas, 0, 0, nullptr);
        return;
    }

    // GameTSCtrl / PlayGui: transparent 3D viewport, render children only
    if (cn == "GameTSCtrl" ||
        (cn != "GuiPlayerView" && cn != "ShowTSCtrl" && EngineClasses::isA(cn, "GuiTSCtrl"))) {
        if (r.hasSceneCamera&&!ctl->editPrimitives.empty()) {
            auto drawWorldLine=[&](const Point3F& a,const Point3F& b,float width,const ColorF& color) {
                struct ClipPoint { float x,y,z,w; };
                const auto& m=r.sceneViewProjection.m;
                auto clipPoint=[&](const Point3F& torque) {
                    const Point3F p=Math::torquePointToYUp(torque);
                    return ClipPoint{
                        m[0][0]*p.x+m[0][1]*p.y+m[0][2]*p.z+m[0][3],
                        m[1][0]*p.x+m[1][1]*p.y+m[1][2]*p.z+m[1][3],
                        m[2][0]*p.x+m[2][1]*p.y+m[2][2]*p.z+m[2][3],
                        m[3][0]*p.x+m[3][1]*p.y+m[3][2]*p.z+m[3][3]};
                };
                ClipPoint start=clipPoint(a),end=clipPoint(b);
                float first=0.0f,last=1.0f;
                const auto plane=[](const ClipPoint& p,int index) {
                    switch (index) {
                        case 0:return p.w+p.x;
                        case 1:return p.w-p.x;
                        case 2:return p.w+p.y;
                        case 3:return p.w-p.y;
                        case 4:return p.w+p.z;
                        default:return p.w-p.z;
                    }
                };
                for (int side=0;side<6;++side) {
                    const float from=plane(start,side),to=plane(end,side);
                    if (from<0.0f&&to<0.0f) return;
                    if ((from<0.0f)!=(to<0.0f)) {
                        const float crossing=from/(from-to);
                        if (from<0.0f) first=std::max(first,crossing);
                        else last=std::min(last,crossing);
                        if (first>last) return;
                    }
                }
                const ClipPoint originalStart=start,originalEnd=end;
                auto interpolate=[&](float t) {
                    return ClipPoint{originalStart.x+(originalEnd.x-originalStart.x)*t,
                                     originalStart.y+(originalEnd.y-originalStart.y)*t,
                                     originalStart.z+(originalEnd.z-originalStart.z)*t,
                                     originalStart.w+(originalEnd.w-originalStart.w)*t};
                };
                start=interpolate(first); end=interpolate(last);
                if (start.w<=1e-7f||end.w<=1e-7f) return;
                const float x0=(start.x/start.w+1.0f)*512.0f;
                const float y0=(1.0f-start.y/start.w)*384.0f;
                const float x1=(end.x/end.w+1.0f)*512.0f;
                const float y1=(1.0f-end.y/end.w)*384.0f;
                if (!std::isfinite(x0)||!std::isfinite(y0)||!std::isfinite(x1)||!std::isfinite(y1)) return;
                const int thickness=std::clamp((int)std::lround(width),1,8);
                for (int i=0;i<thickness;++i) {
                    const float offset=(float)i-(thickness-1)*0.5f;
                    r.drawLine({x0,y0+offset,0},{x1,y1+offset,0},color);
                }
            };
            auto drawCircle=[&](const Point3F& center,const Point3F& normal,float radius,int segments,
                                const ColorF& color) {
                Point3F n=normal;
                const float nlen=std::sqrt(n.x*n.x+n.y*n.y+n.z*n.z);
                if (nlen<1e-8f) n={0,0,1};
                else n={n.x/nlen,n.y/nlen,n.z/nlen};
                Point3F axis=std::abs(n.z)<0.9f?Point3F{0,0,1}:Point3F{0,1,0};
                Point3F u{axis.y*n.z-axis.z*n.y,axis.z*n.x-axis.x*n.z,axis.x*n.y-axis.y*n.x};
                const float ul=std::sqrt(u.x*u.x+u.y*u.y+u.z*u.z);
                if (ul<1e-8f) return;
                u={u.x/ul,u.y/ul,u.z/ul};
                Point3F v{n.y*u.z-n.z*u.y,n.z*u.x-n.x*u.z,n.x*u.y-n.y*u.x};
                Point3F previous{};
                for (int i=0;i<=segments;++i) {
                    const float angle=(float)i*6.28318530718f/segments;
                    Point3F point{center.x+radius*(u.x*std::cos(angle)+v.x*std::sin(angle)),
                                  center.y+radius*(u.y*std::cos(angle)+v.y*std::sin(angle)),
                                  center.z+radius*(u.z*std::cos(angle)+v.z*std::sin(angle))};
                    if (i) drawWorldLine(previous,point,1.0f,color);
                    previous=point;
                }
            };
            for (const auto& primitive:ctl->editPrimitives) {
                switch (primitive.type) {
                    case GuiControl::EditPrimitive::Line:
                        drawWorldLine(primitive.a,primitive.b,primitive.width,primitive.color); break;
                    case GuiControl::EditPrimitive::Triangle:
                        drawWorldLine(primitive.a,primitive.b,1.0f,primitive.color);
                        drawWorldLine(primitive.b,primitive.c,1.0f,primitive.color);
                        drawWorldLine(primitive.c,primitive.a,1.0f,primitive.color);
                        break;
                    case GuiControl::EditPrimitive::Circle:
                        drawCircle(primitive.a,primitive.b,primitive.radius,primitive.segments,primitive.color); break;
                    case GuiControl::EditPrimitive::Sphere:
                        drawCircle(primitive.a,{1,0,0},primitive.radius,primitive.segments,primitive.color);
                        drawCircle(primitive.a,{0,1,0},primitive.radius,primitive.segments,primitive.color);
                        drawCircle(primitive.a,{0,0,1},primitive.radius,primitive.segments,primitive.color);
                        break;
                }
            }
        }
        for (auto* child : ctl->children)
            renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, clip);
        // The t2launch RadarHUD belongs to PlayGui: hidden with it, under
        // the dialogs pushed over it.
        if (ctl->name == "PlayGui" && Engine::instance().hasGame()) {
            // Sit above the HUDs along PlayGui's bottom-left edge (the team
            // score / flag HUD grows with the number of teams).
            float bottom = ctl->extentY;
            const float strip = 2.0f * EyeCandy::RadarInset;
            for (const GuiControl* child : ctl->children) {
                if (!child || !child->visible || child->extentY >= ctl->extentY / 3.0f) continue;
                const bool atBottom = child->posY + child->extentY >= ctl->extentY - 16.0f;
                if (atBottom && child->posX < strip && child->posY > ctl->extentY / 2.0f)
                    bottom = std::min(bottom, child->posY);
            }
            renderRadarHud(Engine::instance().game(), x, y, ctl->extentX, ctl->extentY, bottom);
            renderHorizonCompass(Engine::instance().game(), x, y, ctl->extentX, ctl->extentY);
        }
        return;
    }

    if (isCommanderTool(ctl)) {
        if (Texture* tex = GuiShared::bitmap(ctl->bitmap);
            tex && tex->loaded && tex->width % 4 == 0 && tex->width >= 12 && tex->height > 3) {
            const int frame = GuiBitmapStatePolicy::commanderToolFrame(ctl->checked, ctl->hovered);
            const auto cell = GuiBitmapStatePolicy::horizontalSlice(tex->width, 4, frame);
            // The top atlas row marks the cell width; exclude it and the
            // one-pixel separator border as createBitmapArray would.
            drawTexRegion(r, tex, cell.x, 2.0f, cell.width, float(tex->height - 3),
                          x, y, ctl->extentX, ctl->extentY);
            return;
        }
    }

    // Button types
    if (cn == "GuiButtonCtrl" || cn == "GuiTextButtonCtrl" ||
        cn == "GuiBitmapButtonCtrl" || cn == "ShellButtonCtrl" ||
        cn == "ShellLaunchMenu") {
        ColorF btnFill{0.25f, 0.25f, 0.35f, 1}, btnBorder{0.5f, 0.5f, 0.6f, 1};
        ColorF btnText{1,1,1,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) {
            auto fi = prof->fields.find("fillColor");
            if (fi != prof->fields.end()) parseColor(fi->second.toString(), btnFill);
            auto bi = prof->fields.find("borderColor");
            if (bi != prof->fields.end()) parseColor(bi->second.toString(), btnBorder);
            auto fci = prof->fields.find("fontColor");
            if (fci != prof->fields.end()) parseColor(fci->second.toString(), btnText);
        }
        // Check profile bitmap
        auto loadProfileBmp = [&](const std::string& base, const std::string& ext) -> Texture* {
            return t2Bitmap(r, base + ext);
        };
        Texture* btnTex = nullptr;
        std::string btnBitmapPath;
        std::string bmpBase;
        if (prof) {
            auto bmi = prof->fields.find("bitmap");
            if (bmi != prof->fields.end()) {
                std::string base = bmi->second.toString();
                btnBitmapPath = base;
                for (auto& ext : {".png", ".bm8", ".jpg"}) {
                    btnTex = loadProfileBmp(base, ext);
                    if (btnTex) break;
                }
            }
            auto bbi = prof->fields.find("bitmapBase");
            if (bbi != prof->fields.end()) bmpBase = bbi->second.toString();
        }
        // For ShellLaunchMenu: load bitmapBase with state suffixes (_rol, _act)
        Texture* launchTex = nullptr;
        if (cn == "ShellLaunchMenu" && !bmpBase.empty()) {
            auto tryLaunch = [&](const std::string& suffix) -> Texture* { return t2Bitmap(r, bmpBase + suffix); };
            if (ctl->hovered) launchTex = tryLaunch("_rol");
            if (!launchTex && ctl->menuOpen) launchTex = tryLaunch("_act");
            if (!launchTex) launchTex = tryLaunch("");  // base texture (normal state)
        }
        // Render launch button texture if available (from bitmapBase)
        bool skinned = false; // true when the real T2 skin art was used (no extra hover tint)
        if (launchTex && launchTex->loaded) {
            r.drawTexturedRect({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, launchTex->id);
            skinned = true;
        } else {
        // Faithful T2 ShellBitmapButton rendering: shll_button is a T2 bitmap
        // array (3 interaction states x 3 piece bands).
        Texture* shTex = nullptr;
        const std::vector<T2Cell>* arr = t2SkinArray(r, "shll_button.png", shTex);
        bool haveOwnTex = btnTex && btnTex->loaded;
        if (arr && arr->size() >= 9 && shTex &&
            (!haveOwnTex || (btnTex->width == 54 && btnTex->height == 123))) {
            constexpr int kStates = 3; // normal / hilight / depressed
            int st = ctl->menuOpen ? 2 : (ctl->hovered ? 1 : 0);
            // T2 shell bitmap arrays store pieces as bands (top = LEFT cap,
            // middle = stretchable center, bottom = RIGHT cap) and
            // interaction states as columns — verified against shll_button /
            // shll_entryfield art (left cap's bright edge faces left).
            auto& cL = (*arr)[0 * kStates + st];
            auto& cM = (*arr)[1 * kStates + st];
            auto& cR = (*arr)[2 * kStates + st];
            float cellH = (float)cL.h;
            // Scale uniformly if the control height differs from the native cell
            float sy = (cellH > 0) ? ctl->extentY / cellH : 1.0f;
            float lw = (float)cL.w * sy, rw = (float)cR.w * sy, bh = cellH * sy;
            float midW = std::max(ctl->extentX - lw - rw, 0.0f);
            float fy = y + (ctl->extentY - bh) * 0.5f;

            drawTexRegion(r, shTex, (float)cL.x, (float)cL.y, (float)cL.w, (float)cL.h, x, fy, lw, bh);
        if (midW > 0)
                drawTexRegion(r, shTex, (float)cM.x, (float)cM.y, (float)cM.w, (float)cM.h,
                              x + lw, fy, midW, bh);
            drawTexRegion(r, shTex, (float)cR.x, (float)cR.y, (float)cR.w, (float)cR.h,
                          x + lw + midW, fy, rw, bh);
            skinned = true;
        } else if (!launchTex && btnTex && btnTex->loaded && btnTex->width > btnTex->height * 2) {
            // Horizontal multi-state strip (e.g. gui/shll_soundbutton 104x27 = 4 states):
            // [normal, hover/rollover, pressed, disabled]
            const int n = GuiBitmapStatePolicy::horizontalStateCount(btnTex->width, (int)ctl->extentX);
            int st = ctl->hovered ? 1 : 0;
            const auto slice = GuiBitmapStatePolicy::horizontalSlice(btnTex->width, n, st);
            drawTexRegion(r, btnTex, slice.x, 0, slice.width, (float)btnTex->height,
                          x, y, ctl->extentX, ctl->extentY);
        } else if (!launchTex && btnTex && btnTex->loaded) {
            r.drawTexturedRect({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, btnTex->id);
        }
        } // end else (no launchTex)
        if (!ctl->bitmap.empty()) {
            Texture* tex = t2Bitmap(r, ctl->bitmap);
            if (tex && tex->loaded)
                r.drawTexturedRect({x+2,y+2,0}, {x+ctl->extentX-2,y+ctl->extentY-2,0}, tex->id);
        }
        if (!ctl->text.empty()) {
            ColorF tc{1,1,1,1};
            Font* bf = font;
            float textOfsX = 4, textOfsY = 0;
            std::string justify = "left";
            auto* prof = getProfile(ctl->profileName);
            if (prof) {
                auto fci = prof->fields.find("fontColor");
                if (fci != prof->fields.end())
                    parseColor(fci->second.toString(), tc);
                bf = getProfileFont(prof);
                getTextOffset(prof, textOfsX, textOfsY);
                auto ji = prof->fields.find("justify");
                if (ji != prof->fields.end()) justify = ji->second.toString();
            }
            if (!bf) bf = font;
            float tx = x + textOfsX;
            float ty = y + textOfsY;
            float tw = bf->measure(ctl->text.c_str()).x;
            if (justify == "center") tx = x + (ctl->extentX - tw) * 0.5f;
            else if (justify == "right") tx = x + ctl->extentX - tw - textOfsX;
            bf->render(ctl->text.c_str(), tx, ty, tc, 1.0f);
        }
        // Hover highlight: yellow border for unskinned fallback buttons only —
        // T2 shell skins already signal hover via their hilight state art.
        if (ctl->hovered && !skinned) {
            r.drawRectFill({x-1, y-1, 0}, {x + ctl->extentX + 1, y, 0}, {1.0f, 1.0f, 0.4f, 0.9f});
            r.drawRectFill({x-1, y + ctl->extentY, 0}, {x + ctl->extentX + 1, y + ctl->extentY + 1, 0}, {1.0f, 1.0f, 0.4f, 0.9f});
            r.drawRectFill({x-1, y-1, 0}, {x, y + ctl->extentY + 1, 0}, {1.0f, 1.0f, 0.4f, 0.9f});
            r.drawRectFill({x + ctl->extentX, y-1, 0}, {x + ctl->extentX + 1, y + ctl->extentY + 1, 0}, {1.0f, 1.0f, 0.4f, 0.9f});
        }
        // Popup menu for ShellLaunchMenu (the LAUNCH sidebar).
        // Drawn in a top-most post pass (see GuiRenderer::render) so sibling
        // controls can't paint over the open list.
        if (ctl->menuOpen && !ctl->menuItems.empty())
            s_openPopups.push_back(ctl);
    } else if (cn == "HudChat" || cn == "HudCommandMsg") {
        auto* prof = getProfile(ctl->profileName);
        font = getProfileFont(prof);
        if (font && !ctl->hudLines.empty()) {
            ColorF colors[10];
            profileFontColors(prof, colors);
            const float lineHeight = (float)font->charHeight;
            const int visible = std::max(1, (int)(ctl->extentY / std::max(1.0f, lineHeight)));
            const int first = std::max(0, (int)ctl->hudLines.size() - visible);
            const float startY = y + std::max(0.0f, ctl->extentY - (float)(std::min(visible, (int)ctl->hudLines.size())) * lineHeight);
            for (int i = first; i < (int)ctl->hudLines.size(); ++i)
                font->render(ctl->hudLines[i].c_str(), x, startY + (float)(i - first) * lineHeight,
                             colors[0], 1.0f);
        }
    } else if (cn == "GuiTextCtrl") {
        // GuiTextCtrl::onRender -> renderJustifiedText: the profile's
        // justification (left when the text is wider than the control),
        // centred vertically, clipped to the control, in the profile's
        // font colours.
        auto* prof = getProfile(ctl->profileName);
        font = getProfileFont(prof);
        if (font && !ctl->text.empty()) {
            ColorF colors[10];
            profileFontColors(prof, colors);
            std::string justify;
            if (prof) {
                auto ji = prof->fields.find("justify");
                if (ji != prof->fields.end()) justify = ji->second.toString();
            }
            const float textExtentX = (ctl->name == "LOAD_MapName" ||
                                       ctl->name == "LOAD_MissionType")
                ? std::max(ctl->extentX, 280.0f) : ctl->extentX;
            const float textWidth = font->measure(stripTextColorBytes(ctl->text).c_str()).x;
            float startX = 0.0f;
            if (textWidth <= textExtentX) {
                if (strcasecmp(justify.c_str(), "right") == 0) startX = textExtentX - textWidth;
                else if (strcasecmp(justify.c_str(), "center") == 0) startX = std::floor((textExtentX - textWidth) / 2.0f);
            }
            const float startY = std::floor((ctl->extentY - (float)font->charHeight) / 2.0f);
            // Text that fits its control needs no clip of its own (any
            // enclosing clip is already active).
            const bool fits = textWidth <= textExtentX && (float)font->charHeight <= ctl->extentY;
            if (fits) drawTextN(font, ctl->text, x + startX, y + startY, colors);
            float cx = x, cy = y, cw = textExtentX, ch = ctl->extentY;
            if (clip) {
                const float right = std::min(x + textExtentX, clip->x + clip->w);
                const float bottom = std::min(y + ctl->extentY, clip->y + clip->h);
                cx = std::max(x, clip->x);
                cy = std::max(y, clip->y);
                cw = right - cx;
                ch = bottom - cy;
            }
            if (!fits && cw > 0.0f && ch > 0.0f) {
                r.flushSpriteBatch();
                const GuiScissorState saved;
                int sx, sy, sw, sh;
                guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight, cx, cy, cw, ch, sx, sy, sw, sh);
                glEnable(GL_SCISSOR_TEST);
                glScissor(sx, sy, sw, sh);
                drawTextN(font, ctl->text, x + startX, y + startY, colors);
                r.flushSpriteBatch();
                saved.restore();
            }
        }
    } else if (cn == "DebugView") {
        auto* prof = getProfile(ctl->profileName);
        font = getProfileFont(prof);
        if (font) {
            ColorF colors[10];
            profileFontColors(prof, colors);
            for (size_t i = 0; i < ctl->debugTextLines.size(); ++i) {
                const std::string& line = ctl->debugTextLines[i];
                if (line.empty()) continue;
                ColorF color = colors[0];
                if (!ctl->debugTextColors[i].empty())
                    parseColor(ctl->debugTextColors[i], color);
                font->render(line.c_str(), x, y + (float)i * font->charHeight, color, 1.0f);
            }
        }
        if (r.hasSceneCamera) {
            auto project=[&](const Point3F& torque,float& sx,float& sy) {
                const Point3F p=Math::torquePointToYUp(torque);
                const auto& m=r.sceneViewProjection.m;
                const float cx=m[0][0]*p.x+m[0][1]*p.y+m[0][2]*p.z+m[0][3];
                const float cy=m[1][0]*p.x+m[1][1]*p.y+m[1][2]*p.z+m[1][3];
                const float cw=m[3][0]*p.x+m[3][1]*p.y+m[3][2]*p.z+m[3][3];
                if (cw<=1e-7f) return false;
                sx=(cx/cw+1.0f)*512.0f;
                sy=(1.0f-cy/cw)*384.0f;
                return std::isfinite(sx)&&std::isfinite(sy);
            };
            for (const auto& source:ctl->debugLines) {
                Point3F a{},b{},rgb{};
                if (std::sscanf(source.c_str(),"%f %f %f\t%f %f %f\t%f %f %f",
                    &a.x,&a.y,&a.z,&b.x,&b.y,&b.z,&rgb.x,&rgb.y,&rgb.z)!=9) continue;
                float x0,y0,x1,y1;
                if (!project(a,x0,y0)||!project(b,x1,y1)) continue;
                r.drawLine({x0,y0,0},{x1,y1,0},{rgb.x,rgb.y,rgb.z,1.0f});
            }
        }
    } else if (cn == "GuiMLTextCtrl" || cn == "GuiMessageVectorCtrl") {
        // Rich text inside a scroll control moves with the scroll position (a plain, top-anchored scroll;
        // the console and message-vector views keep their own bottom-anchored handling).
        if (cn == "GuiMLTextCtrl" && ctl->fields.find("messageVector") == ctl->fields.end()) {
            for (GuiControl* sp = ctl->parent; sp; sp = sp->parent) {
                if (sp->className != "GuiScrollCtrl") continue;
                bool consoleChild = false;
                std::function<void(GuiControl*)> find = [&](GuiControl* c) {
                    for (auto* ch : c->children) {
                        if (ch->className.find("Console") != std::string::npos) consoleChild = true;
                        if (!consoleChild) find(ch);
                    }
                };
                find(sp);
                if (!consoleChild) { y -= sp->scrollY; x -= sp->scrollX; }
                break;
            }
        }
        // Torque clips a control to its ancestors' bounds, so rich text that grows past a plain container
        // (the credits roll inside its pane) is cut at that container's edges, not drawn over the frame.
        // Scroll controls and scripted containers with their own clipping are left to their own handling.
        struct MlClip {
            decltype(r)& renderer;
            GuiScissorState saved;
            bool on = false;
            ~MlClip() {
                if (!on) return;
                renderer.flushSpriteBatch();
                saved.restore();
            }
        } mlClip{r, {}, false};
        if (ctl->parent && (ctl->parent->className == "GuiControl" ||
                            isLobbyChatScroll(ctl->parent->parent)) &&
            ctl->parent->extentX > 0 && ctl->parent->extentY > 0) {
            const auto [px, py] = guiControlAbsolutePosition(ctl->parent, canvas);
            float cx = px + scrollOfsX, cy = py + scrollOfsY, cxe = cx + ctl->parent->extentX, cye = cy + ctl->parent->extentY;
            if (clip) {
                cx = std::max(cx, clip->x);
                cy = std::max(cy, clip->y);
                cxe = std::min(cxe, clip->x + clip->w);
                cye = std::min(cye, clip->y + clip->h);
            }
            if (cxe > cx && cye > cy) {
                r.flushSpriteBatch();
                int sx, sy, sw, sh;
                guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight, cx, cy, cxe - cx, cye - cy, sx, sy, sw, sh);
                glEnable(GL_SCISSOR_TEST);
                glScissor(sx, sy, sw, sh);
                mlClip.on = true;
            }
        }
        // Rich text renderer — parses GuiMLTextCtrl markup tags
        auto vectorIt = ctl->fields.find("messageVector");
        if (vectorIt != ctl->fields.end()) {
            if (auto* vector = ScriptEngine::instance().findObject(vectorIt->second.c_str())) {
                const int count = vector->internals["__lineCount"].toInt();
                std::string lines;
                for (int i = 0; i < count; ++i) {
                    if (i) lines += "\n";
                    lines += vector->internals["__line" + std::to_string(i)].toString();
                }
                ctl->text = lines;
            }
        }
        auto* prof = getProfile(ctl->profileName);
        if (prof) font = getProfileFont(prof);
        // GuiControlProfile::mFontColors: fontColor, fontColorHL, fontColorNA,
        // fontColorSEL, then fontColors[4..9]. Text starts in fontColor.
        ColorF colourTable[10];
        for (auto& c : colourTable) c = {1, 1, 1, 1};
        if (prof) {
            static const char* named[4] = {"fontColor", "fontColorHL", "fontColorNA", "fontColorSEL"};
            for (int k = 0; k < 10; ++k) {
                auto it = prof->fields.find("fontColors[" + std::to_string(k) + "]");
                if (it == prof->fields.end() && k < 4) it = prof->fields.find(named[k]);
                if (it != prof->fields.end()) parseColor(it->second.toString(), colourTable[k]);
            }
        }
        ColorF curColor = colourTable[0];
        ColorF stackColor = curColor;
        auto getHexColor = [](const std::string& hex) -> ColorF {
            if (hex.size() < 6) return {1,1,1,1};
            auto h2i = [](char c) -> int { if (c>='0'&&c<='9') return c-'0'; if (c>='a'&&c<='f') return c-'a'+10; if (c>='A'&&c<='F') return c-'A'+10; return 0; };
            int r = h2i(hex[0])*16 + h2i(hex[1]);
            int g = h2i(hex[2])*16 + h2i(hex[3]);
            int b = h2i(hex[4])*16 + h2i(hex[5]);
            return {(float)r/255.0f, (float)g/255.0f, (float)b/255.0f, 1};
        };
        enum class Justify { Left, Center, Right };
        Justify curJust = Justify::Left;
        // kind: 0 text/bitmap, 1 line break, 2 tab, 3 left-margin move.
        struct RichSpan { std::string text; std::string fontName; int fontSize{}; ColorF color{1,1,1,1}; Justify justify{Justify::Left}; bool isLink{}; std::string linkTarget; std::string bitmap;
                          int kind = 0; int tagId = 0; float lmargin = 0; float rmargin = -1; int tabSet = -1;
                          int clipId = -1; float clipW = 0; };
        // GuiMLTextCtrl <tab:a,b,...> stop lists, in control pixels.
        std::vector<std::vector<float>> tabSets;
        const float mlWidth = std::max(1.0f, ctl->extentX - 4);
        // Flush current span into list
        auto flushSpan = [&](std::vector<RichSpan>& s, RichSpan& c) {
            if (c.text.empty() && c.bitmap.empty()) return;
            if (!c.bitmap.empty()) { s.push_back(c); c.bitmap.clear(); return; }
            s.push_back(c);
            c.text.clear();
            c.isLink = false;
            c.linkTarget.clear();
        };
        // Parse text into spans
        auto parseRich = [&](const std::string& src) -> std::vector<RichSpan> {
            std::vector<RichSpan> spans;
            RichSpan cur;
            std::vector<RichSpan> styleStack; // <spush>/<spop>: font and color
            int nextClip = 0;
            cur.fontName = font ? font->fontName : "";
            cur.fontSize = font ? font->fontSize : 12;
            cur.color = curColor;
            cur.justify = curJust;
            size_t i = 0;
            while (i < src.size()) {
                if (src[i] == '<') {
                    const size_t ce = TextLayout::richTagEnd(src, i);
                    if (ce == std::string::npos) { cur.text += src[i++]; continue; }
                    std::string tag = src.substr(i+1, ce-i-1);
                    i = ce + 1;
                    if (tag == "just:center") { flushSpan(spans, cur); cur.justify = Justify::Center; }
                    else if (tag == "just:left") { flushSpan(spans, cur); cur.justify = Justify::Left; }
                    else if (tag == "just:right") { flushSpan(spans, cur); cur.justify = Justify::Right; }
                    else if (tag.substr(0, 5) == "font:") {
                        flushSpan(spans, cur);
                        auto rest = tag.substr(5);
                        auto cl = rest.rfind(':');
                        if (cl != std::string::npos) { cur.fontName = rest.substr(0, cl); cur.fontSize = atoi(rest.substr(cl+1).c_str()); }
                    }
                    else if (tag.substr(0, 6) == "color:") {
                        flushSpan(spans, cur);
                        cur.color = getHexColor(tag.substr(6));
                    }
                    else if (tag.substr(0, 2) == "a:") {
                        auto tabPos = tag.find('\t');
                        if (tabPos == std::string::npos) tabPos = tag.find("\\tab");
                        if (tabPos != std::string::npos) {
                            flushSpan(spans, cur);
                            cur.isLink = true;
                            cur.linkTarget = tag.substr(tabPos + (tag[tabPos]=='\\'?5:1));
                        }
                    }
                    else if (tag == "/a") { flushSpan(spans, cur); cur.isLink = false; cur.linkTarget.clear(); }
                    else if (tag == "spush") { flushSpan(spans, cur); styleStack.push_back(cur); }
                    else if (tag == "spop") {
                        flushSpan(spans, cur);
                        if (!styleStack.empty()) {
                            cur.fontName = styleStack.back().fontName;
                            cur.fontSize = styleStack.back().fontSize;
                            cur.color = styleStack.back().color;
                            styleStack.pop_back();
                        }
                    }
                    else if (tag.rfind("tag:", 0) == 0) {
                        flushSpan(spans, cur);
                        RichSpan marker = cur;
                        marker.kind = 4;
                        marker.tagId = std::atoi(tag.c_str() + 4);
                        spans.push_back(std::move(marker));
                    }
                    else if (tag.rfind("clip:", 0) == 0 || tag.rfind("clip%:", 0) == 0) {
                        flushSpan(spans, cur);
                        const bool pct = tag[4] == '%';
                        const float v = (float)atof(tag.substr(pct ? 6 : 5).c_str());
                        cur.clipId = nextClip++;
                        cur.clipW = pct ? mlWidth * v / 100.0f : v;
                    }
                    else if (tag == "/clip") { flushSpan(spans, cur); cur.clipId = -1; cur.clipW = 0; }
                    else if (tag.rfind("tab:", 0) == 0) {
                        flushSpan(spans, cur);
                        std::vector<float> stops;
                        std::string list = tag.substr(4) + ",";
                        std::string value;
                        for (char c : list) {
                            if (c == ',') { if (!value.empty()) stops.push_back((float)atof(value.c_str())); value.clear(); }
                            else value += c;
                        }
                        tabSets.push_back(std::move(stops));
                        cur.tabSet = (int)tabSets.size() - 1;
                    }
                    else if (tag.rfind("lmargin:", 0) == 0 || tag.rfind("lmargin%:", 0) == 0) {
                        flushSpan(spans, cur);
                        const bool pct = tag[7] == '%';
                        const float v = (float)atof(tag.substr(pct ? 9 : 8).c_str());
                        cur.lmargin = pct ? mlWidth * v / 100.0f : v;
                        RichSpan move = cur;
                        move.text.clear(); move.bitmap.clear(); move.kind = 3;
                        spans.push_back(move);
                    }
                    else if (tag.rfind("rmargin:", 0) == 0 || tag.rfind("rmargin%:", 0) == 0) {
                        flushSpan(spans, cur);
                        const bool pct = tag[7] == '%';
                        const float v = (float)atof(tag.substr(pct ? 9 : 8).c_str());
                        cur.rmargin = pct ? mlWidth * v / 100.0f : v;
                    }
                    else if (tag.substr(0, 8) == "BITMAP:") {
                        flushSpan(spans, cur);
                        RichSpan imgSpan;
                        imgSpan.bitmap = tag.substr(8);
                        spans.push_back(imgSpan);
                    }
                } else if (src[i] == '\n' || src[i] == '\t') {
                    flushSpan(spans, cur);
                    RichSpan mark = cur;
                    mark.text.clear(); mark.bitmap.clear(); mark.isLink = false;
                    if (src[i] == '\n' && cn == "GuiMessageVectorCtrl")
                        cur.justify = Justify::Left;
                    mark.kind = src[i] == '\n' ? 1 : 2;
                    spans.push_back(mark);
                    i++;
                } else {
                    // dglDrawTextN colour bytes: 0x2-0x8, 0xb, 0xc, 0xe pick
                    // colours 0-9; 15 resets to the anchor, 16/17 push/pop.
                    static const int remap[15] = {0, 0, 0, 1, 2, 3, 4, 5, 6, 0, 0, 7, 8, 0, 9};
                    const unsigned char b = (unsigned char)src[i];
                    if ((b >= 2 && b <= 8) || b == 11 || b == 12 || b == 14) {
                        flushSpan(spans, cur);
                        cur.color = colourTable[remap[b]];
                    } else if (b == 15) {
                        flushSpan(spans, cur);
                        cur.color = colourTable[0];
                    } else if (b == 16) {
                        stackColor = cur.color;
                    } else if (b == 17) {
                        flushSpan(spans, cur);
                        cur.color = stackColor;
                    } else if (b >= 32) cur.text += src[i];
                    i++;
                }
            }
            flushSpan(spans, cur);
            return spans;
        };
        ctl->mlTagPositions.clear();
        auto spans = parseRich(ctl->text);
        // GuiMLTextCtrl::reflow: text flows from the left margin and wraps at
        // the right margin; a tab moves to the next stop; once a line is done
        // each right/center justified run aligns within its margins.
        auto spanFont = [&](const RichSpan& sp) -> Font* {
            Font* f = Engine::instance().renderer().getFont(sp.fontName.c_str(), sp.fontSize);
            return f ? f : font;
        };
        auto textWidth = [&](const RichSpan& sp, const std::string& t) {
            Font* f = spanFont(sp);
            return f ? f->measure(t.c_str(), 1.0f).x : (float)t.size() * 8;
        };
        struct Placed { int span; float x; float w; std::string text; };
        std::vector<std::vector<Placed>> mlLines;
        std::vector<Placed> mlLine;
        auto rightOf = [&](const RichSpan& sp) { return sp.rmargin >= 0 ? std::min(sp.rmargin, mlWidth) : mlWidth; };
        auto finishLine = [&]() {
            for (size_t a = 0; a < mlLine.size();) {
                const RichSpan& first = spans[mlLine[a].span];
                size_t b = a + 1;
                while (b < mlLine.size() && spans[mlLine[b].span].justify == first.justify &&
                       spans[mlLine[b].span].rmargin == first.rmargin &&
                       spans[mlLine[b].span].lmargin == first.lmargin)
                    ++b;
                const float left = mlLine[a].x, end = mlLine[b - 1].x + mlLine[b - 1].w;
                float shift = 0;
                if (first.justify == Justify::Right) shift = rightOf(first) - end;
                else if (first.justify == Justify::Center)
                    shift = first.lmargin + (rightOf(first) - first.lmargin - (end - left)) * 0.5f - left;
                if (shift > 0 || first.justify == Justify::Center)
                    for (size_t k = a; k < b; ++k) mlLine[k].x += shift;
                a = b;
            }
            mlLines.push_back(std::move(mlLine));
            mlLine.clear();
        };
        float pen = 0;
        for (int si = 0; si < (int)spans.size(); ++si) {
            const RichSpan& sp = spans[si];
            if (sp.kind == 4) {
                ctl->mlTagPositions.emplace(sp.tagId,(float)mlLines.size() * (font ? font->charHeight : 12));
                continue;
            }
            if (sp.kind == 1) { finishLine(); pen = sp.lmargin; continue; }
            // A margin set before anything is on the line starts the line
            // there; later on the line it only moves the pen forward.
            if (sp.kind == 3) { if (mlLine.empty() || pen < sp.lmargin) pen = sp.lmargin; continue; }
            if (sp.kind == 2) {
                float next = -1;
                if (sp.tabSet >= 0)
                    for (float stop : tabSets[sp.tabSet]) if (stop > pen) { next = stop; break; }
                pen = next >= 0 ? next : pen + textWidth(sp, " ");
                continue;
            }
            if (!sp.bitmap.empty()) {
                Texture* tex = Engine::instance().renderer().loadTexture(sp.bitmap.c_str());
                const float bw = tex ? (float)tex->width : 0;
                if (pen + bw > rightOf(sp) && !mlLine.empty()) { finishLine(); pen = sp.lmargin; }
                mlLine.push_back({si, pen, bw, {}});
                pen += bw;
                continue;
            }
            std::string rest = sp.text;
            if (sp.clipId >= 0) {
                // <clip:N>: the clipped run shows only what fits N pixels
                // past where it started.
                static thread_local std::map<int, float> clipStart;
                if (si == 0 || spans[si - 1].clipId != sp.clipId) clipStart[sp.clipId] = pen;
                const float limit = clipStart[sp.clipId] + sp.clipW - pen;
                while (!rest.empty() && textWidth(sp, rest) > limit) rest.pop_back();
                if (!rest.empty()) {
                    const float w = textWidth(sp, rest);
                    mlLine.push_back({si, pen, w, rest});
                    pen += w;
                }
                continue;
            }
            while (!rest.empty()) {
                const float room = rightOf(sp) - pen;
                const float w = textWidth(sp, rest);
                if (w <= room) { mlLine.push_back({si, pen, w, rest}); pen += w; break; }
                // Wrap at the last word that fits; a word wider than the
                // whole line stays on its own line.
                size_t cut = std::string::npos;
                for (size_t sp2 = rest.find(' '); sp2 != std::string::npos; sp2 = rest.find(' ', sp2 + 1)) {
                    if (textWidth(sp, rest.substr(0, sp2)) <= room) cut = sp2;
                    else break;
                }
                if (cut == std::string::npos) {
                    if (!mlLine.empty()) { finishLine(); pen = sp.lmargin; continue; }
                    cut = rest.find(' ');
                    if (cut == std::string::npos) { mlLine.push_back({si, pen, w, rest}); pen += w; break; }
                }
                const std::string head = rest.substr(0, cut);
                mlLine.push_back({si, pen, textWidth(sp, head), head});
                finishLine();
                pen = sp.lmargin;
                rest = rest.substr(cut + 1);
            }
        }
        if (!mlLine.empty() || mlLines.empty()) finishLine();
        // GuiMessageVectorCtrl (autoSizeHeight): the control is as tall as
        // its wrapped lines, and a view scrolled to the bottom stays there as
        // lines arrive (lineInserted) -- its position inside the scroll
        // content is the scroll offset pageUp/DownMessageHud adjust.
        GuiControl* scroll = ctl->parent ? ctl->parent->parent : nullptr;
        if (cn == "GuiMessageVectorCtrl" && isLobbyChatScroll(scroll)) {
            const int height = std::max((int)ctl->minExtentY,
                (ctl->text.empty() ? 0 : (int)mlLines.size()) * font->charHeight + 4);
            const int newY = guiLobbyChatY((int)ctl->parent->extentY, height, scroll->scrollY);
            if (newY != ctl->posY || height != ctl->extentY) {
                y += newY - ctl->posY;
                GuiRenderer::resizeControl(ctl, (int)ctl->posX, newY, (int)ctl->extentX, height);
            }
        } else if (cn == "GuiMessageVectorCtrl" && prof &&
            VMValue(prof->fields.count("autoSizeHeight") ? prof->fields.at("autoSizeHeight").toString() : "").toBool()) {
            const int lineCount = ctl->text.empty() ? 0 : (int)mlLines.size();
            const int contentH = lineCount * font->charHeight + 4;
            const int oldH = (int)ctl->extentY;
            if (contentH != oldH && ctl->parent) {
                const int viewH = (int)ctl->parent->extentY;
                const int oldY = (int)ctl->posY;
                const bool atBottom = oldY + oldH <= viewH + 1;
                const int newY = atBottom ? std::min(0, viewH - contentH) : oldY;
                GuiRenderer::resizeControl(ctl, (int)ctl->posX, newY, (int)ctl->extentX, contentH);
                y += (float)(newY - oldY);
            }
        }
        float lineY = y + 2;
        const float lineH = (float)font->charHeight;
        for (const auto& placedLine : mlLines) {
            if (lineY < y) { lineY += lineH; continue; } // scrolled off the top
            for (const Placed& placed : placedLine) {
                const RichSpan& sp = spans[placed.span];
                const float px = x + 2 + placed.x;
                if (!sp.bitmap.empty()) {
                    Texture* tex = Engine::instance().renderer().loadTexture(sp.bitmap.c_str());
                    if (tex && tex->loaded) {
                        float bw = (float)tex->width, bh = (float)tex->height;
                        Engine::instance().renderer().drawTexturedRectUV({px, lineY, 0}, {px + bw, lineY + bh, 0}, tex->id, 0, 0, 1, 1);
                    }
                    continue;
                }
                Font* spf = spanFont(sp);
                if (!spf) continue;
                const float lyOff = spf->charHeight < lineH ? (lineH - spf->charHeight) * 0.5f : 0.0f;
                ColorF col = sp.color;
                if (sp.isLink) col = {0.3f, 0.7f, 1, 1};
                spf->render(placed.text.c_str(), px, lineY + lyOff, col, 1.0f);
            }
            lineY += lineH;
        }
    } else if (cn == "GuiTerrPreviewCtrl") {
        r.drawRectFill({x,y,0},{x+ctl->extentX,y+ctl->extentY,0},{0.08f,0.09f,0.12f,1.0f});
        if (ctl->terraformerPreview.loaded)
            r.drawTexturedRect({x,y,0},{x+ctl->extentX,y+ctl->extentY,0},ctl->terraformerPreview.id);
        r.drawRectFill({x,y,0},{x+ctl->extentX,y+1,0},{0.4f,0.5f,0.7f,0.9f});
        r.drawRectFill({x,y+ctl->extentY-1,0},{x+ctl->extentX,y+ctl->extentY,0},{0.4f,0.5f,0.7f,0.9f});
    } else if (cn == "GuiBitmapCtrl" || cn == "GuiChunkedBitmapCtrl" || cn == "GuiFadeinBitmapCtrl") {
        std::string bmpPath;
        auto* prof = getProfile(ctl->profileName);
        // Support useVariable: bitmap path from a console variable
        auto* sobj = ctl->scriptObject();
        if (sobj) {
            auto uv = sobj->fields.find("useVariable");
            if (uv != sobj->fields.end() && uv->second.toBool()) {
                auto vi = sobj->fields.find("variable");
                if (vi != sobj->fields.end())
                    bmpPath = Console::instance().getStringVariable(vi->second.toString().c_str(), "");
            }
        }
        if (bmpPath.empty() && prof) { auto bi = prof->fields.find("bitmap"); if (bi != prof->fields.end()) bmpPath = bi->second.toString(); }
        if (bmpPath.empty()) bmpPath = ctl->bitmap;
        ColorF bgColor{0.15f, 0.15f, 0.2f, 1};
        if (prof) { auto bi = prof->fields.find("fillColor"); if (bi != prof->fields.end()) parseColor(bi->second.toString(), bgColor); }
        // GuiChunkedBitmapCtrl without a bitmap draws a dark background (not the profile's fillColor)
        if (ctl->aviPlayback) GuiShared::updateAvi(*ctl);
        if (ctl->aviFrameTexture.loaded) {
            r.drawTexturedRect({x,y,0},{x+ctl->extentX,y+ctl->extentY,0},ctl->aviFrameTexture.id);
        } else if (ctl->terraformerPreview.loaded) {
            r.drawTexturedRect({x,y,0},{x+ctl->extentX,y+ctl->extentY,0},ctl->terraformerPreview.id);
        } else if (bmpPath.empty() && cn == "GuiChunkedBitmapCtrl") {
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.08f, 0.08f, 0.12f, 1});
        } else if (!bmpPath.empty()) {
            Texture* tex = t2Bitmap(r, bmpPath);
            if (tex && tex->loaded) {
                const std::string wrapValue=GuiShared::field(*ctl,"wrap");
                const bool wrap=wrapValue=="1"||strcasecmp(wrapValue.c_str(),"true")==0;
                if (cn=="GuiBitmapCtrl"&&wrap) {
                    int startX=0,startY=0;
                    const std::string start=GuiShared::field(*ctl,"bitmapStartPoint");
                    if (!start.empty()) std::sscanf(start.c_str(),"%d %d",&startX,&startY);
                    const float shiftX=(float)(startX%tex->width);
                    const float shiftY=(float)(startY%tex->height);
                    const float firstX=x-shiftX, firstY=y-shiftY;
                    for (float tileY=firstY;tileY<y+ctl->extentY;tileY+=tex->height) {
                        for (float tileX=firstX;tileX<x+ctl->extentX;tileX+=tex->width) {
                            const float left=std::max(x,tileX), top=std::max(y,tileY);
                            const float right=std::min(x+ctl->extentX,tileX+tex->width);
                            const float bottom=std::min(y+ctl->extentY,tileY+tex->height);
                            if (right>left&&bottom>top)
                                drawTexRegion(r,tex,left-tileX,top-tileY,right-left,bottom-top,
                                              left,top,right-left,bottom-top);
                        }
                    }
                } else if (cn=="GuiChunkedBitmapCtrl") {
                    const float widthScale=ctl->extentX/(float)tex->width;
                    const float heightScale=ctl->extentY/(float)tex->height;
                    for (int sourceY=0;sourceY<tex->height;sourceY+=256) {
                        const int sourceHeight=std::min(256,tex->height-sourceY);
                        for (int sourceX=0;sourceX<tex->width;sourceX+=256) {
                            const int sourceWidth=std::min(256,tex->width-sourceX);
                            const float destX=x+sourceX*widthScale;
                            const float destY=y+sourceY*heightScale;
                            const float destW=sourceWidth*widthScale;
                            const float destH=sourceHeight*heightScale;
                            drawTexRegion(r,tex,(float)sourceX,(float)sourceY,(float)sourceWidth,
                                          (float)sourceHeight,destX,destY,destW,destH);
                        }
                    }
                } else {
                    r.drawTexturedRect({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, tex->id);
                }
            } else
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.08f, 0.08f, 0.12f, 1});
        } else if (strcmp(ctl->name.c_str(), "LaunchGui") == 0) {
            // LaunchGui background: try menu background, then gradient
            Texture* bgTex = r.loadTexture("menu/background.png");
            if (bgTex && bgTex->loaded)
                r.drawTexturedRect({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, bgTex->id);
            else
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.08f,0.08f,0.12f,1});
        }
        // No bitmap: GuiChunkedBitmapCtrl is transparent (children paint over it)
        // Fade overlay for GuiFadeinBitmapCtrl
        if (cn == "GuiFadeinBitmapCtrl") {
            FadeState* fs = gr->getFadeState(ctl, false);
            if (fs && fs->currentAlpha < 1.0f)
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0,0,0, 1.0f - fs->currentAlpha});
        }
    } else if (cn == "GuiTextEditCtrl" || cn == "GuiLoginPasswordCtrl") {
        ColorF fc{0.3f,0.3f,0.35f,1}, tc{0.8f,0.8f,1,1};
        std::string bmp;
        auto* prof = getProfile(ctl->profileName);
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fc);
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), tc);
            auto bi = prof->fields.find("bitmap"); if (bi != prof->fields.end()) bmp = bi->second.toString();
        }
        Texture* fieldTex = nullptr;
        if (!bmp.empty()) fieldTex = t2Bitmap(r, bmp);
        // Shell entry field: T2 bitmap array (pieces as rows: left cap /
        // center / right cap; states as columns). Caps natural size, center
        // stretched — same recipe as the original ShellTextEditCtrl.
        Texture* fieldTex2 = nullptr;
        // GuiTextEditCtrl::onRender with an opaque, bitmapless profile (the
        // editor's GuiInspectorTextEditProfile): the fill colour and, with a
        // border, the border colour; the shell's entry field skin otherwise.
        bool plainField = false;
        if (prof && bmp.empty()) {
            auto oi = prof->fields.find("opaque");
            const std::string opaque = oi == prof->fields.end() ? std::string() : oi->second.toString();
            plainField = opaque == "1" || strcasecmp(opaque.c_str(), "true") == 0;
        }
        const std::vector<T2Cell>* farr = plainField ? nullptr : t2SkinArray(r, "shll_entryfield.png", fieldTex2);
        float textOffX = 3.0f; // text inset from control left
        if (plainField) {
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, fc);
            auto bi = prof->fields.find("border");
            const std::string border = bi == prof->fields.end() ? std::string() : bi->second.toString();
            if (!border.empty() && border != "0" && strcasecmp(border.c_str(), "false") != 0) {
                ColorF bc{0, 0, 0, 1};
                auto bci = prof->fields.find("borderColor");
                if (bci != prof->fields.end()) parseColor(bci->second.toString(), bc);
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + 1, 0}, bc);
                r.drawRectFill({x, y + ctl->extentY - 1, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, bc);
                r.drawRectFill({x, y, 0}, {x + 1, y + ctl->extentY, 0}, bc);
                r.drawRectFill({x + ctl->extentX - 1, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, bc);
            }
        } else if (farr && farr->size() >= 6) {
            // shll_entryfield is 36px wide: TWO state columns (normal / focused)
            // x THREE piece bands (top = left cap, middle = center, bottom =
            // right cap). Cells are band-major: [L0 L1 C0 C1 R0 R1].
            bool focused = (ctl == gr->getFocused());
            int st = focused ? 1 : 0;
            auto& cL = (*farr)[0 + st];
            auto& cF = (*farr)[2 + st];
            auto& cR = (*farr)[4 + st];
            float cellH = (float)cL.h, lw = (float)cL.w, rw = (float)cR.w, midW = ctl->extentX - lw - rw;
            // The left cap contains the field's border — text starts inside it
            textOffX = lw + 2.0f;
            if (midW < 0) midW = 0;
            float sy = (cellH > 0 && ctl->extentY > 0) ? ctl->extentY / cellH : 1.0f;
            float bh = cellH * sy;
            float fy = y + (ctl->extentY - bh) * 0.5f;
            r.drawTexturedRectUV({x,fy,0},{x+lw,fy+bh,0}, fieldTex2->id,
                (float)cL.x/fieldTex2->width,(float)cL.y/fieldTex2->height,
                (float)(cL.x+cL.w)/fieldTex2->width,(float)(cL.y+cL.h)/fieldTex2->height);
            r.drawTexturedRectUV({x+lw+midW,fy,0},{x+lw+midW+rw,fy+bh,0}, fieldTex2->id,
                (float)cR.x/fieldTex2->width,(float)cR.y/fieldTex2->height,
                (float)(cR.x+cR.w)/fieldTex2->width,(float)(cR.y+cR.h)/fieldTex2->height);
            // Fill center (stretched)
            if (midW > 0)
                r.drawTexturedRectUV({x+lw,fy,0},{x+lw+midW,fy+bh,0}, fieldTex2->id,
                    (float)cF.x/fieldTex2->width,(float)cF.y/fieldTex2->height,
                    (float)(cF.x+cF.w)/fieldTex2->width,(float)(cF.y+cF.h)/fieldTex2->height);
        } else {
            if (fieldTex && fieldTex->loaded)
                r.drawTexturedRect({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, fieldTex->id);
            else
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, fc);
        }
        if (font) {
            // GuiTextEditCtrl 'password': one '*' per character.
            const std::string passwordField = GuiShared::field(*ctl, "password");
            const bool masked = passwordField == "1" || strcasecmp(passwordField.c_str(), "true") == 0;
            const std::string display = masked ? std::string(ctl->text.size(), '*') : ctl->text;
            // Use the profile font face/size and honor its font color
            auto* prof = getProfile(ctl->profileName);
            Font* ef = prof ? getProfileFont(prof) : nullptr;
            if (!ef) ef = font;
            // Center the profile font's glyph box vertically in the field.
            float textH = ef->charHeight * ef->defaultScale;
            float textY = y + ((float)ctl->extentY - textH) * 0.5f;
            ef->render(display.c_str(), x + textOffX, textY, tc, 1.0f);
            // The selected block, in the profile's fontColorHL over its
            // fillColorHL as GuiTextEditCtrl::drawText does.
            if (ctl == gr->getFocused() && ctl->blockEnd > ctl->blockStart &&
                ctl->blockEnd <= (int)display.size()) {
                ColorF highlight{0.2f, 0.4f, 0.9f, 0.6f};
                if (prof) {
                    auto fh = prof->fields.find("fillColorHL");
                    if (fh != prof->fields.end()) parseColor(fh->second.toString(), highlight);
                }
                const float x0 = ef->measure(display.substr(0, (size_t)ctl->blockStart).c_str(), 1.0f).x;
                const float x1 = ef->measure(display.substr(0, (size_t)ctl->blockEnd).c_str(), 1.0f).x;
                r.drawRectFill({x + textOffX + x0, textY, 0}, {x + textOffX + x1, textY + textH, 0}, highlight);
            }
            // Cursor when focused
            if (ctl == gr->getFocused()) {
                float preW = ef->measure(display.substr(0, ctl->cursorPos).c_str(), 1.0f).x;
                r.drawRectFill({x + textOffX + preW, textY, 0}, {x + textOffX + preW + 2, textY + textH, 0}, {1,1,1,1});
            }
        }
    } else if (cn == "GuiListBoxCtrl" || cn == "GuiTextListCtrl") {
        ColorF fc{0.15f,0.15f,0.2f,1}, tc{0.9f,0.9f,1,1}, selFc{0.3f,0.3f,0.5f,1}, selTc{1,1,1,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fc);
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), tc);
            auto sfi = prof->fields.find("selectionColor"); if (sfi != prof->fields.end()) parseColor(sfi->second.toString(), selFc);
            auto sfci = prof->fields.find("fontColorSEL"); if (sfci != prof->fields.end()) parseColor(sfci->second.toString(), selTc);
        }
        r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, fc);
        Texture* selectedBar = getShellTex(r, "shll_bar_act.png");
        // Find scroll offset from parent scroll container
        float listScrollY = 0;
        GuiControl* sp = ctl->parent;
        while (sp) {
            if (sp->className == "GuiScrollCtrl") {
                listScrollY = sp->scrollY;
                break;
            }
            sp = sp->parent;
        }
        // ShellFancyArray (headerBitmap): a header of column tabs above rows
        // of the list's rowHeight.
        float headerH = 0;
        float lineH = textListRowHeight(*ctl, &headerH);
        if (headerH > 0) drawFancyArrayHeader(r, *ctl, GuiShared::field(*ctl, "headerBitmap"), x, y);
        // Get enumerate setting from ScriptObject
        // Draw visible rows
        float viewH = (sp ? sp->extentY : ctl->extentY) - headerH;
        int visibleRows = (int)(viewH / lineH) + 2;
        int totalRows = (int)ctl->listRows.size();
        int scrollRow = (int)(listScrollY / lineH);
        float rowY = y + headerH - fmodf(listScrollY, lineH);
        // The shell art's rollover bar goes behind the row under the pointer.
        Texture* rolloverBar = getShellTex(r, "shll_bar_rol.png");
        int hoverRow = -1;
        if (rolloverBar && rolloverBar->loaded && ctl->className != "DbgFileView") {
            int mmx = 0, mmy = 0;
            gr->mapMouse(Engine::instance().platform().input().mouseX, Engine::instance().platform().input().mouseY, mmx, mmy);
            if (mmx >= x && mmx < x + ctl->extentX && mmy >= rowY && mmy < y + (sp ? sp->extentY : ctl->extentY))
                hoverRow = scrollRow + (int)((mmy - rowY) / lineH);
        }
        for (int i = scrollRow; i < totalRows && (i - scrollRow) < visibleRows; i++, rowY += lineH) {
            bool isSel = (i == ctl->selectedRow);
            const bool isHover = !isSel && i == hoverRow && rolloverBar && rolloverBar->loaded;
            if (isHover) {
                for (float bx = x; bx < x + ctl->extentX; bx += 2.0f)
                    drawTexRegion(r, rolloverBar, 0, 0, 2, rolloverBar->height,
                                  bx, rowY, std::min(2.0f, x + ctl->extentX - bx), lineH);
            }
            if (isSel) {
                if (selectedBar && selectedBar->loaded) {
                    for (float bx = x; bx < x + ctl->extentX; bx += 2.0f)
                        drawTexRegion(r, selectedBar, 0, 0, 2, selectedBar->height,
                                      bx, rowY, std::min(2.0f, x + ctl->extentX - bx), lineH);
                } else {
                    r.drawRectFill({x, rowY, 0}, {x + ctl->extentX, rowY + lineH, 0}, selFc);
            }
            }
            const std::string& row = ctl->listRows[i];
            const size_t tab = row.find('\t');
            const std::string command = row.substr(0, tab);
            const std::string key = tab == std::string::npos ? std::string() : row.substr(tab + 1);
            ColorF rowColor = isSel ? selTc : tc;
            // Rows use the list profile's font (ShellTextArrayProfile: $ShellFont).
            Font* rowFont = prof ? getProfileFont(prof) : font;
            if (!rowFont) rowFont = font;
            // Centre the text in the row's bar: the bar spans lineH while the
            // profile font's cell can be taller than the grid's default font.
            const float ty = rowFont ? rowY + (lineH - (float)rowFont->charHeight) * 0.5f : rowY + 1;
            auto styleIt = ctl->fields.find("rowStyle" + std::to_string(i));
            if (styleIt != ctl->fields.end()) {
                const std::string prefix = "styleSet" + styleIt->second;
                auto typeIt = ctl->fields.find(prefix + ".fontType");
                auto sizeIt = ctl->fields.find(prefix + ".fontSize");
                if (typeIt != ctl->fields.end() && sizeIt != ctl->fields.end())
                    rowFont = r.getFont(typeIt->second.c_str(),
                                        std::max(1, atoi(sizeIt->second.c_str())));
                const std::string colorKey = isSel ? ".fontColorSEL" : ".fontColor";
                auto colorIt = ctl->fields.find(prefix + colorKey);
                if (colorIt != ctl->fields.end()) parseColor(colorIt->second, rowColor);
            }
            auto rowColorIt = ctl->fields.find("rowColor" + std::to_string(i));
            if (!isSel && rowColorIt != ctl->fields.end())
                parseColor(rowColorIt->second, rowColor);
            auto activeIt = ctl->fields.find("rowActive" + std::to_string(i));
            if (!isSel && activeIt != ctl->fields.end() &&
                activeIt->second != "1" && activeIt->second != "true") {
                rowColor.r *= 0.55f;
                rowColor.g *= 0.55f;
                rowColor.b *= 0.55f;
                rowColor.a *= 0.65f;
            }
            if (rowFont) {
                if (!ctl->listColumns.empty()) {
                    std::vector<std::string> columns;
                    size_t start = 0;
                    for (size_t end = row.find('\t');; end = row.find('\t', start)) {
                        columns.push_back(row.substr(start, end == std::string::npos ? end : end - start));
                        if (end == std::string::npos) break;
                        start = end + 1;
                    }
                    float columnX = x + 3;
                    for (size_t ci = 0; ci < ctl->listColumns.size(); ++ci) {
                        const auto& column = ctl->listColumns[ci];
                        const std::string value = ci < columns.size() ? columns[ci] : std::string();
                        const float width = column.width > 0 ? column.width : ctl->extentX - (columnX - x);
                        if (column.format.find("icon") != std::string::npos) {
                            // An icon column's cell names bitmaps, ':' between
                            // several (lobby voice: "lobby_icon_speak:lobby_icon_listen").
                            float iconX = columnX;
                            size_t from = 0;
                            while (from <= value.size() && !value.empty()) {
                                const size_t colon = value.find(':', from);
                                const std::string icon = value.substr(from, colon == std::string::npos ? std::string::npos : colon - from);
                                if (Texture* tex = icon.empty() ? nullptr : t2Bitmap(r, "gui/" + icon); tex && tex->loaded) {
                                    const float iw = std::min((float)tex->width, columnX + width - iconX);
                                    if (iw > 0)
                                        drawTexRegion(r, tex, 0, 0, iw, (float)tex->height, iconX,
                                                      rowY + (lineH - (float)tex->height) * 0.5f, iw, (float)tex->height);
                                    iconX += (float)tex->width;
                                }
                                if (colon == std::string::npos) break;
                                from = colon + 1;
                            }
                            columnX += width;
                            continue;
                        }
                        // A cell shows only what fits its column.
                        std::string shown = value;
                        while (!shown.empty() && rowFont->measure(shown.c_str()).x > width - 3.0f) shown.pop_back();
                        float textX = columnX;
                        const float textWidth = rowFont->measure(shown.c_str()).x;
                        if (column.format.find("center") != std::string::npos)
                            textX += std::max(0.0f, (width - textWidth) * 0.5f);
                        else if (column.format.find("right") != std::string::npos)
                            textX += std::max(0.0f, width - textWidth - 3.0f);
                        rowFont->render(shown.c_str(), textX, ty, rowColor, 1.0f);
                        columnX += width;
                    }
                } else {
                    if (ctl->className=="DbgFileView") {
                        const std::string lineNumber=std::to_string(i+1);
                        ColorF gutterColor{0.55f,0.58f,0.62f,1.0f};
                        if (font)
                            font->render(lineNumber.c_str(),x+2.0f,ty,gutterColor,1.0f);
                        const std::string marker="debugBreak:"+lineNumber;
                        const std::string possible="debugBreakPosition:"+lineNumber;
                        const bool hasBreak=ctl->fields.find(marker)!=ctl->fields.end();
                        const bool canBreak=ctl->fields.find(possible)!=ctl->fields.end();
                        if (hasBreak||canBreak) {
                            const ColorF markerColor=hasBreak?ColorF{1.0f,0.15f,0.12f,1.0f}:
                                                             ColorF{0.48f,0.52f,0.58f,1.0f};
                            const float markerX=x+34.0f;
                            const float markerY=rowY+(lineH-6.0f)*0.5f;
                            r.drawRectFill({markerX,markerY,0},{markerX+6.0f,markerY+6.0f,0},markerColor);
                        }
                        rowFont->render(row.c_str(),x+44.0f,ty,rowColor,1.0f);
                    } else {
                        // GuiTextListCtrl "columns" are start offsets, one per
                        // TAB-separated cell ("0 200" puts the key column past a
                        // 169px list, so retail never shows it).
                        float keyX = 136.0f;
                        const std::string cols = GuiShared::field(*ctl, "columns");
                        if (!cols.empty()) {
                            float first = 0, second = 0;
                            const int n = std::sscanf(cols.c_str(), "%f %f", &first, &second);
                            if (n >= 2) keyX = second;
                        }
                        rowFont->render(command.c_str(), x + 3, ty, rowColor, 1.0f);
                        if (!key.empty() && x + keyX < x + ctl->extentX)
                            rowFont->render(key.c_str(), x + keyX, ty, rowColor, 1.0f);
                    }
                }
            }
        }
    } else if (cn == "GuiTreeView" && ObjectTree::isObjectTree(*ctl)) {
        r.flushSpriteBatch();
        ObjectTree::render(*ctl, x, y);
        r.flushSpriteBatch();
    } else if (cn == "GuiTreeView" || cn == "GuiTreeViewCtrl") {
        r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.08f, 0.09f, 0.12f, 1.0f});
        const float rowHeight = font ? font->charHeight + 3.0f : 16.0f;
        float rowY = y + 2.0f;
        Texture* treeIcons=nullptr;
        if (auto* prof=getProfile(ctl->profileName)) {
            auto bitmap=prof->fields.find("bitmap");
            if (bitmap!=prof->fields.end()) treeIcons=GuiShared::bitmap(bitmap->second.toString());
        }
        std::function<void(int, int)> drawBranch = [&](int parent, int depth) {
            for (const auto& item : ctl->treeItems) {
                if (item.parent != parent || rowY > y + ctl->extentY) continue;
                const bool selected = item.id == ctl->selectedTreeItem;
                if (selected)
                    r.drawRectFill({x, rowY, 0}, {x + ctl->extentX, rowY + rowHeight, 0},
                                   {0.2f, 0.35f, 0.55f, 0.8f});
                const int image=item.expanded?item.expandedImage:item.normalImage;
                constexpr float iconWidth=18.0f,iconHeight=12.0f;
                Texture* itemIcons=item.icon.empty()?nullptr:GuiShared::bitmap(item.icon);
                if (!itemIcons||!itemIcons->loaded) itemIcons=treeIcons;
                if (itemIcons&&itemIcons->loaded&&item.icon.size()&&
                    itemIcons!=treeIcons) {
                    drawTexRegion(r,itemIcons,0.0f,0.0f,(float)itemIcons->width,(float)itemIcons->height,
                                  x+4.0f+depth*14.0f,rowY+(rowHeight-iconHeight)*0.5f,
                                  iconWidth,iconHeight);
                } else if (itemIcons&&itemIcons->loaded&&image>=0&&
                    (float)(image+1)*iconHeight<=itemIcons->height) {
                    drawTexRegion(r,treeIcons,0.0f,(float)image*iconHeight,iconWidth,iconHeight,
                                  x+4.0f+depth*14.0f,rowY+(rowHeight-iconHeight)*0.5f,
                                  iconWidth,iconHeight);
                }
                if (font)
                    font->render(item.text.c_str(), x + 24.0f + depth * 14.0f,
                                 rowY + 1.0f, selected ? ColorF{1,1,1,1} : ColorF{0.8f,0.85f,0.9f,1}, 1.0f);
                rowY += rowHeight;
                if (item.expanded) drawBranch(item.id, depth + 1);
            }
        };
        drawBranch(0, 0);
    } else if (cn == "GuiCheckBoxCtrl" || cn == "GuiRadioCtrl") {
        ColorF tc{1,1,1,1}, tcHL{-1,-1,-1,1};
        std::string justify;
        auto* prof = getProfile(ctl->profileName);
        std::string radioBmp;
        if (prof) {
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), tc);
            auto fhi = prof->fields.find("fontColorHL"); if (fhi != prof->fields.end()) parseColor(fhi->second.toString(), tcHL);
            auto bmi = prof->fields.find("bitmap"); if (bmi != prof->fields.end()) radioBmp = bmi->second.toString();
            auto ji = prof->fields.find("justify"); if (ji != prof->fields.end()) justify = ji->second.toString();
        }
        float sz = 16;
        bool drewAtlas = false;
        float labelLeft = -1.0f; // the label area starts here when the bar is drawn
        // ShellToggleButton / ShellRadioButton: the profile bitmap (shll_radio)
        // is five equal rows: box off, box on, bar tile, bar end cap and the
        // hover glow. The box sits at the left, the bar runs from it to the
        // control's right edge and the label is drawn on the bar.
        Texture* cbTex = radioBmp.empty() ? nullptr : GuiShared::bitmap(radioBmp);
        if (cbTex && cbTex->loaded && cbTex->height % 5 == 0) {
            const std::array<std::array<int, 4>, 5>& cells = toggleBitmapCells(cbTex);
            const float rowH = (float)cbTex->height / 5.0f;
            const float scale = std::min(1.0f, ctl->extentY / rowH);
            const float top = y + (ctl->extentY - rowH * scale) * 0.5f;
            auto draw = [&](int row, float dx, float dw) {
                const auto& c = cells[row];
                // A stretched tile samples between its edge texel centres so
                // filtering never blends in the transparent neighbours.
                const float inset = dw > c[2] * scale + 0.5f ? 0.5f : 0.0f;
                drawTexRegion(r, cbTex, (float)c[0] + inset, row * rowH + (float)c[1],
                              (float)c[2] - 2.0f * inset, (float)c[3],
                              dx, top + c[1] * scale, dw, c[3] * scale);
            };
            const auto& box = cells[ctl->checked ? 1 : 0];
            draw(ctl->checked ? 1 : 0, x + box[0] * scale, box[2] * scale);
            const float barLeft = x + (box[0] + box[2]) * scale;
            const float capW = cells[3][2] * scale;
            const float barRight = x + ctl->extentX - capW;
            if (barRight > barLeft) {
                draw(2, barLeft, barRight - barLeft);
                draw(3, barRight, capW);
                labelLeft = barLeft;
            }
            if (ctl->hovered) draw(4, x + cells[4][0] * scale, cells[4][2] * scale);
            sz = (box[0] + box[2]) * scale;
            drewAtlas = true;
        }
        if (!drewAtlas) {
            if (cn == "GuiCheckBoxCtrl") {
                sz = std::min({16.0f, ctl->extentX, ctl->extentY});
                const float boxY = y + (ctl->extentY - sz) * 0.5f;
                const ColorF border = ctl->hovered ? ColorF{0.2f, 0.65f, 0.6f, 1}
                                                    : ColorF{0.35f, 0.42f, 0.46f, 1};
                r.drawRectFill({x, boxY, 0}, {x + sz, boxY + sz, 0}, border);
                r.drawRectFill({x + 1, boxY + 1, 0},
                               {x + sz - 1, boxY + sz - 1, 0},
                               {0.08f, 0.11f, 0.14f, 1});
                if (ctl->checked) {
                    const ColorF mark{0.35f, 0.9f, 0.82f, 1};
                    r.drawLine({x + 3, boxY + sz * 0.55f, 0},
                               {x + sz * 0.43f, boxY + sz - 3, 0}, mark);
                    r.drawLine({x + sz * 0.43f, boxY + sz - 3, 0},
                               {x + sz - 2, boxY + 3, 0}, mark);
                }
            } else {
                ColorF bg = ctl->checked ? ColorF{0.3f,0.5f,0.8f,1} : ColorF{0.5f,0.5f,0.6f,1};
                r.drawRectFill({x, y, 0}, {x + sz, y + sz, 0}, bg);
            }
        }
        if (prof) font = getProfileFont(prof);
        if (font && !ctl->text.empty()) {
            // fontColorNA while inactive, fontColorHL under the mouse.
            ColorF rtc = (ctl->hovered && tcHL.r >= 0) ? tcHL : tc;
            if (!ctl->active && prof) {
                auto na = prof->fields.find("fontColorNA");
                if (na != prof->fields.end()) parseColor(na->second.toString(), rtc);
            }
            float tx0 = labelLeft >= 0.0f ? labelLeft : x + sz + 4;
            float availW = ctl->extentX - (tx0 - x);
            float ttw = font->measure(ctl->text.c_str()).x;
            float tx = tx0;
            float ty2 = std::floor(y + (ctl->extentY - (float)font->charHeight) * 0.5f);
            if (strcasecmp(justify.c_str(), "center") == 0)
                tx = std::floor(tx0 + std::max((availW - ttw) * 0.5f, 0.f));
            font->render(ctl->text.c_str(), tx, ty2, rtc, 1.0f);
        }
    } else if (cn == "GuiSliderCtrl") {
        ColorF fc{0.4f,0.4f,0.5f,1}, kc{0.7f,0.7f,0.8f,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) { auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fc); }
        // Normalize value to 0..1
        float range = ctl->sliderMax - ctl->sliderMin;
        float norm = range > 0 ? (ctl->sliderValue - ctl->sliderMin) / range : 0.5f;
        if (norm < 0) norm = 0;
        if (norm > 1) norm = 1;
        // ShellSliderProfile uses gui/shll_scroll: a horizontal scroll bar with
        // the +/- arrows at the ends and a fixed-size thumb on the field.
        const ScrollTex& sField = getScrollTex(r, "shll_scroll_horzfield.png");
        const ScrollTex& sBar = getScrollTex(r, "shll_scroll_horzbar.png");
        const ScrollTex& sBtn = getScrollTex(r, "shll_scroll_horzbuttons.png");
        if (sField.tex && sBar.tex && sBtn.tex && sField.cell(1, 0)) {
            const float g = 4.0f;
            const float thickness = (float)sField.cell(1, 0)->h;
            const float btnS = sBtn.cell(0, 0) ? (float)sBtn.cell(0, 0)->h : thickness + 8.0f;
            const float arrowLen = btnS - 2.0f * g;
            const float trackY = std::floor((ctl->extentY - thickness) * 0.5f);
            const float btnY = y + trackY - g;
            const float lowW = ctl->usePlusMinus ? sliderEndLabelWidth(ctl, "LOW") : 0.0f;
            const float highW = ctl->usePlusMinus ? sliderEndLabelWidth(ctl, "HIGH") : 0.0f;
            const float trackL = lowW;
            const float rightArrowX = ctl->extentX - highW;
            const float leftW = (float)sField.cell(0, 0)->w, rightW = (float)sField.cell(2, 0)->w;
            const int state = ctl->hovered ? 1 : 0;
            if (ctl->usePlusMinus) {
                Font* lf = getProfileFont(getProfile(ctl->profileName));
                ColorF lc{60 / 255.0f, 180 / 255.0f, 180 / 255.0f, 1};
                if (auto* lp = getProfile(ctl->profileName)) {
                    auto fi = lp->fields.find("fontColor");
                    if (fi != lp->fields.end()) parseColor(fi->second.toString(), lc);
                }
                if (lf) {
                    const float ty = y + (ctl->extentY - (float)lf->charHeight) * 0.5f;
                    lf->render("LOW", x + 3, ty, lc, 1.0f);
                    lf->render("HIGH", x + ctl->extentX - highW + 3, ty, lc, 1.0f);
                }
            }
            drawT2Cell(r, sField, 0, 0, x + trackL, y + trackY, leftW, thickness);
            const float midW = rightArrowX - trackL - leftW - rightW;
            if (midW > 0) drawT2Cell(r, sField, 1, 0, x + trackL + leftW, y + trackY, midW, thickness);
            drawT2Cell(r, sField, 2, 0, x + rightArrowX - rightW, y + trackY, rightW, thickness);
            const float capL = (float)sBar.cell(0, 0)->w, capR = (float)sBar.cell(2, 0)->w;
            const float thumbW = std::max(capL + capR - 2.0f * g, 10.0f);
            const float travel = rightArrowX - trackL - thumbW;
            const float thumbX = x + trackL + std::clamp(norm, 0.0f, 1.0f) * std::max(travel, 0.0f);
            const float thumbH = (float)sBar.cell(0, 0)->h;
            const float midT = thumbW - capL - capR + 2.0f * g;
            drawT2Cell(r, sBar, 0, state, thumbX - g, btnY, capL, thumbH);
            if (midT > 0) drawT2Cell(r, sBar, 1, state, thumbX - g + capL, btnY, midT, thumbH);
            drawT2Cell(r, sBar, 2, state, thumbX - g + capL + std::max(midT, 0.0f), btnY, capR, thumbH);
            return;
        }
        float barY = y + ctl->extentY * 0.4f;
        float barH = ctl->extentY * 0.2f;
        float barInset = ctl->usePlusMinus ? 16 : 0;
        float barX = x + barInset;
        float barW = ctl->extentX - barInset * 2;
        float knobX = barX + barW * norm;
        // Bar
        r.drawRectFill({barX, barY, 0}, {barX + barW, barY + barH, 0}, fc);
        // Filled portion
        r.drawRectFill({barX, barY, 0}, {knobX, barY + barH, 0}, {fc.r*1.5f, fc.g*1.5f, fc.b*1.5f, 1});
        // Knob
        r.drawRectFill({knobX-4, y+2, 0}, {knobX+4, y+ctl->extentY-2, 0}, kc);
        // +/- buttons
        if (ctl->usePlusMinus) {
            ColorF btnC{0.3f,0.3f,0.4f,1};
            if (ctl->hovered) btnC = {0.4f,0.5f,0.6f,1};
            r.drawRectFill({x, barY-2, 0}, {x+14, barY+barH+2, 0}, btnC);
            r.drawRectFill({x+ctl->extentX-14, barY-2, 0}, {x+ctl->extentX, barY+barH+2, 0}, btnC);
            if (font) {
                font->render("-", x+5, barY-1, {1,1,1,1}, 1.0f);
                font->render("+", x+ctl->extentX-9, barY-1, {1,1,1,1}, 1.0f);
            }
        }
    } else if (cn == "GuiProgressCtrl") {
        ColorF bg{0.2f,0.2f,0.25f,1}, fg{0.0f,0.4f,0.8f,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) { auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), bg); }
        r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, bg);
        const float progress = std::clamp(ctl->hudValueSet ? ctl->hudValue : 0.0f, 0.0f, 1.0f);
        r.drawRectFill({x, y, 0}, {x + ctl->extentX * progress, y + ctl->extentY, 0}, fg);
    } else if (cn == "GuiVoteCtrl") {
        // GuiVoteCtrl::onRender: the yes share in green from the left, the no
        // share in red after it, each blinking over 500 ms once past the pass
        // hash. Each rect is the control's rect moved down 10 and shortened
        // by 20, drawn under the control's clip rect.
        const GuiControl::VoteValues& v = ctl->vote;
        const int w = (int)ctl->extentX;
        const float blink = [] {
            const int time = (int)(uint32_t)(uint64_t)(Timer::now() * 1000.0); // Platform::getVirtualMilliseconds
            const float alpha = float(time % 500) / 250.0f;
            return alpha > 1.0f ? 1.0f - (alpha - 1.0f) : alpha;
        }();
        // dglDrawRectFill(RectI): glRecti from the point to point + extent - 1.
        auto fill = [&](int px, int pw, int alpha, float red, float green) {
            float x0 = (float)px, x1 = (float)(px + pw - 1);
            float y0 = y + 10.0f, y1 = y + 10.0f + (ctl->extentY - 20.0f) - 1.0f;
            if (x1 < x0) std::swap(x0, x1);
            if (y1 < y0) std::swap(y0, y1);
            x0 = std::max(x0, x); x1 = std::min(x1, x + ctl->extentX);
            y0 = std::max(y0, y); y1 = std::min(y1, y + ctl->extentY);
            if (x1 > x0 && y1 > y0)
                r.drawRectFill({x0, y0, 0}, {x1, y1, 0}, {red, green, 0.0f, alpha / 255.0f});
        };
        const int yesWidth = v.yes < 1.0f ? (int)((float)w * (1.0f - v.yes)) : w;
        if (yesWidth > 0) {
            int alpha = 255;
            if (v.yes >= v.pass) alpha = (int)(alpha * blink);
            fill((int)x, v.yes < 1.0f ? w - yesWidth : w, alpha, 0.0f, 1.0f);
        }
        const int noWidth = (int)((float)w * v.no);
        if (noWidth > 0) {
            int alpha = 255;
            if (v.no >= 1.0f - v.pass) alpha = (int)(alpha * blink);
            fill((int)x + (int)((float)w * v.yes), noWidth, alpha, 1.0f, 0.0f);
        }
    } else if (cn == "GuiConsoleVariableCtrl") {
        std::string expression;
        auto ei = ctl->fields.find("expression");
        if (ei != ctl->fields.end()) expression = ei->second;
        std::string value = expression.empty() ? std::string() :
            Console::instance().getStringVariable(expression.c_str(), "");
        if (value.empty()) {
            if (expression == "$OpenGL::triCount3") value = std::to_string(r.stats.triangles);
            else if (expression == "$FPS::Real") value = "0";
        }
        if (font && !value.empty()) {
            auto* prof = getProfile(ctl->profileName);
            Font* vf = prof ? getProfileFont(prof) : font;
            vf->render(value.c_str(), x + 2, y + 2, {0.8f, 0.9f, 1.0f, 1.0f}, 1.0f);
        }
    } else if (cn == "GuiConsole") {
        // The console's own extent is unreliable (unset controls get a default
        // 100x30). Size the translucent bg and line count to the enclosing
        // GuiScrollCtrl's viewport, matching T2's line-driven console layout.
        float scrollOfsY = 0;
        float cw = ctl->extentX, ch = ctl->extentY;
        GuiControl* sp = ctl->parent;
        while (sp) {
            if (sp->className == "GuiScrollCtrl") {
                scrollOfsY = sp->scrollY;
                cw = sp->extentX;
                ch = sp->extentY;
                break;
            }
            sp = sp->parent;
        }
        r.drawRectFill({x, y, 0}, {x + cw, y + ch, 0}, {0, 0, 0, 0.75f});
        // Use the console profile's font (Lucida Console) at its native size so
        // the console text renders crisp instead of the default overlay font
        // blown up by a 1.5x scale.
        Font* consFont = getProfileFont(getProfile(ctl->profileName));
        if (consFont) {
            auto& lines = Console::instance().getLog();
            float lh = (float)consFont->charHeight;
            if (lh < 1.f) lh = 12;
            int visLines = (int)(ch / lh);
            int totalLines = (int)lines.size();
            int topLine = totalLines - visLines - (int)(scrollOfsY / lh);
            if (topLine < 0) topLine = 0;
            int maxChars = (int)(cw / lh);
            if (maxChars < 1) maxChars = 1;
            float ly = y;
            for (int i = topLine; i < totalLines && (i - topLine) < visLines; i++, ly += lh) {
                ColorF col{0.7f, 0.7f, 0.7f, 0.9f};
                const std::string& line = lines[i];
                if (line.find("[ERROR]") == 0)       col = {1, 0.2f, 0.2f, 0.9f};
                else if (line.find("[WARN]") == 0)   col = {1, 0.8f, 0.2f, 0.9f};
                else if (line.find("[INFO]") == 0)   col = {0.7f, 0.7f, 1, 0.9f};
                else if (line.find("[DEBUG]") == 0)  col = {0.5f, 0.5f, 0.5f, 0.7f};
                if ((int)line.size() > maxChars)
                    consFont->render(line.c_str(), x + 4, ly, col, 1.0f, false, maxChars);
                else
                    consFont->render(line.c_str(), x + 4, ly, col, 1.0f);
            }
        }
    } else if (cn == "GuiConsoleEditCtrl") {
        ColorF bg{0,0,0,0.85f}, tc{0,1,0,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), bg);
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), tc);
        }
        r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, bg);
        if (font) {
            std::string prompt = "> " + ctl->text;
            static float cursorTimer = 0;
            cursorTimer += 0.02f;
            bool cursorOn = ((int)(cursorTimer / 0.4f) % 2) == 0;
            if (cursorOn) prompt += '_';
            font->render(prompt.c_str(), x + 4, y + 3, tc, 1.5f);
        }
    } else if (cn == "ShellPaneCtrl" || cn == "GuiPaneControl" ||
               cn.find("ShellPane") == 0 || cn == "ShellDlgFrame") {
        ColorF fc{0.12f,0.12f,0.15f,1.0f}, txc{1,1,1,1};
        Font* paneTitleFont = font;
        auto* prof = getProfile(ctl->profileName);
        // Shell panes use the retail skin named by the profile's bitmapBase:
        // gui/shll (ShellPaneProfile) or gui/dlg (ShellDlgPaneProfile, the
        // dialog frame). Both are a fill, a top glow and the "U" frame (a
        // gradient strip down each side joined by a solid bottom band), under
        // a title band with the title centred in it.
        const std::string paneBase = prof && prof->fields.count("bitmapBase")
            ? prof->fields["bitmapBase"].toString() : std::string();
        const bool shllBase = paneBase.find("gui/shll") == 0;
        const bool shellSkin = cn != "ShellDlgFrame" && (shllBase || paneBase.find("gui/dlg") == 0);
        const char* skinPre = shllBase ? "shll_" : "dlg_";
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fc);
            // Don't use profile fontColor for panes — it's designed for the original game's lighter title bars
            paneTitleFont = getProfileFont(prof);
        }
        if (shellSkin) fc = ColorF{1, 1, 1, 1}; // the fill texture carries its own alpha
        else {
            if (fc.a < 1.0f) fc.a = 1.0f; // force opaque
            // Opaque dark background behind everything
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.12f, 0.12f, 0.15f, 1.0f});
        }
        // The body (fill, glow, title bar) is as wide as the inner edge of the
        // "U" frame; the frame's gradient strips sit outside it.
        const float paneInset = shellSkin ? 16.0f : 0.0f;
        // Fill background with fieldfill texture (small tile on top)
        const std::vector<BmpCell>* fillCells = nullptr;
        Texture* fillTex = getShellTexWithCells(r, (std::string(skinPre) + "fieldfill.png").c_str(), fillCells);
        if (fillTex && fillTex->loaded) {
            auto& src = fillCells && fillCells->size() >= 1 ? (*fillCells)[0] : BmpCell{0,0,fillTex->width,fillTex->height};
            GLint oldS, oldT; glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &oldS); glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, &oldT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            auto* ss = ShaderManager::getSpriteShader(); if (ss) {
                ss->bind(); ss->setUniform("uProjection",r.projection); ss->setUniform("uView",r.view);
                ss->setUniform("uUseTexture",int32_t(1)); ss->setUniform("uTexture",int32_t(0));
                glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, fillTex->id);
                struct SV{float x,y,z;float u,v;float r,g,b,a;};
                const float fx=x+paneInset, fw=ctl->extentX-paneInset*2;
                SV v[4]={{fx,y,0,0,0,fc.r,fc.g,fc.b,fc.a},{fx+fw,y,0,fw/src.w,0,fc.r,fc.g,fc.b,fc.a},{fx,y+ctl->extentY,0,0,ctl->extentY/src.h,fc.r,fc.g,fc.b,fc.a},{fx+fw,y+ctl->extentY,0,fw/src.w,ctl->extentY/src.h,fc.r,fc.g,fc.b,fc.a}};
                uint32_t ids[]={0,1,2,1,3,2};
                drawQuadBatch(v, sizeof(v), ids, sizeof(ids));
            }
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,oldS); glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,oldT);
        } else r.drawRectFill({x+paneInset,y,0},{x+ctl->extentX-paneInset,y+ctl->extentY,0},fc);
        if (shellSkin) {
            const float pw = ctl->extentX, ph = ctl->extentY;
            // Top glow: the field gradient under the title bar, fading to the
            // fill colour by its last row.
            if (Texture* grade = getShellTex(r, (std::string(skinPre) + "fieldgrade.png").c_str())) {
                const float srcH = (float)grade->height;
                float gh = std::min(srcH, ph);
                r.drawTexturedRectUV({x + paneInset, y, 0}, {x + pw - paneInset, y + gh, 0}, grade->id,
                                     0, 0, 1, gh / srcH);
            }
            // Side strips: 16x238 gradient with the rounded bottom corner,
            // anchored to the bottom; the right strip is the left mirrored.
            if (Texture* end = getShellTex(r, (std::string(skinPre) + "frame_end.png").c_str())) {
                // Short panes squeeze the whole fade into the pane instead of
                // cropping its top (which left a hard edge under the titlebar).
                float eh = std::min((float)end->height, ph);
                float v0 = 0.0f;
                float ew = (float)end->width;
                r.drawTexturedRectUV({x, y + ph - eh, 0}, {x + ew, y + ph, 0}, end->id, 0, v0, 1, 1);
                r.drawTexturedRectUV({x + pw - ew, y + ph - eh, 0}, {x + pw, y + ph, 0}, end->id, 1, v0, 0, 1);
                // Solid bottom band between the corners
                if (Texture* edge = getShellTex(r, (std::string(skinPre) + "frame_edge.png").c_str()))
                    r.drawTexturedRect({x + ew, y + ph - (float)edge->height, 0}, {x + pw - ew, y + ph, 0}, edge->id);
            }
        }
        // Load textures for frame edges and title tab
        const std::vector<BmpCell>* edgeCells = nullptr;
        Texture* edgeTex = getShellTexWithCells(r, (std::string(skinPre) + "frame_edge.png").c_str(), edgeCells);
        const std::vector<BmpCell>* tabCells = nullptr;
        Texture* tabTex = getShellTexWithCells(r, (std::string(skinPre) + "titletab.png").c_str(), tabCells);
        bool hasTitle = !ctl->text.empty() && tabTex && tabTex->loaded;
        // Frame edges using dlg_frame_edge (only for ShellDlgFrame, not content panes)
        if (cn == "ShellDlgFrame" && edgeTex && edgeTex->loaded) {
            auto doEdge = [&](float ex,float ey,float ew,float eh, const BmpCell& s, bool tileX, bool tileY) {
                float u0=(float)s.x/edgeTex->width,v0=(float)s.y/edgeTex->height;
                float u1=(float)(s.x+s.w)/edgeTex->width,v1=(float)(s.y+s.h)/edgeTex->height;
                GLint ow; glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,&ow);
                if(tileX)glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
                if(tileY)glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
                auto*ss2=ShaderManager::getSpriteShader(); if(ss2){
                    ss2->bind();ss2->setUniform("uProjection",r.projection);ss2->setUniform("uView",r.view);
                    ss2->setUniform("uUseTexture",int32_t(1));ss2->setUniform("uTexture",int32_t(0));
                    glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,edgeTex->id);
                    struct SV{float x,y,z;float u,v;float r,g,b,a;};
                    float ru=tileX?ew/s.w:u1-u0, rv=tileY?eh/s.h:v1-v0;
                    SV v[4]={{ex,ey,0,0,0,1,1,1,1},{ex+ew,ey,0,ru,0,1,1,1,1},{ex,ey+eh,0,0,rv,1,1,1,1},{ex+ew,ey+eh,0,ru,rv,1,1,1,1}};
                    uint32_t ids[]={0,1,2,1,3,2};
                    drawQuadBatch(v, sizeof(v), ids, sizeof(ids));
                }
                glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,ow);
            };
            BmpCell ec{0,0,edgeTex->width,edgeTex->height};
            if(edgeCells&&edgeCells->size()>=1) ec=(*edgeCells)[0];
            if (!hasTitle) doEdge(x,y,ctl->extentX,ec.h,ec,true,false); // top edge only if no title
            doEdge(x,y+ctl->extentY-ec.h,ctl->extentX,ec.h,ec,true,false); // bottom
            doEdge(x,y,ec.w,ctl->extentY,ec,false,true); // left
            doEdge(x+ctl->extentX-ec.w,y,ec.w,ctl->extentY,ec,false,true); // right
        }
        const float tbx = x + paneInset, tbw = ctl->extentX - paneInset * 2;
        // Title tab (3-strip or full stretch)
        if (!ctl->text.empty() && tabTex && tabTex->loaded && tabCells && tabCells->size() >= 3) {
            int st = 0;
            auto& cL=(*tabCells)[st],&cM=(*tabCells)[1+st],&cR=(*tabCells)[2+st];
            float th=(float)tabTex->height, txtW=(float)ctl->text.size()*8.0f*1.0f+16;
            float lw=(float)cL.w, rw=(float)cR.w, midW=std::max(txtW-lw-rw,0.0f);
            auto* ss3=ShaderManager::getSpriteShader(); if(ss3){
                ss3->bind();ss3->setUniform("uProjection",r.projection);ss3->setUniform("uView",r.view);
                ss3->setUniform("uUseTexture",int32_t(1));ss3->setUniform("uTexture",int32_t(0));
                glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,tabTex->id);
                struct SV{float tbx,y,z;float u,v;float r,g,b,a;};
                float ty=y-th*0.5f, bh=th;
                uint32_t ids[]={0,1,2,1,3,2};
                auto dq=[&](float qx,float qy,float qw,float qh,const BmpCell& s,bool tx){
                    if(qw<=0||qh<=0)return;
                    float u0=(float)s.x/tabTex->width,v0=(float)s.y/tabTex->height;
                    float u1=(float)(s.x+s.w)/tabTex->width,v1=(float)(s.y+s.h)/tabTex->height;
                    if(tx){
                        GLint ow;glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,&ow);
                        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
                        float rp=qw/s.w;
                        SV v[4]={{qx,qy,0,0,v0,1,1,1,1},{qx+qw,qy,0,rp,v0,1,1,1,1},{qx,qy+qh,0,0,v1,1,1,1,1},{qx+qw,qy+qh,0,rp,v1,1,1,1,1}};
                        drawQuadBatch(v, sizeof(v), ids, sizeof(ids));
                        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,ow);
                    } else {
                        SV v[4]={{qx,qy,0,u0,v0,1,1,1,1},{qx+qw,qy,0,u1,v0,1,1,1,1},{qx,qy+qh,0,u0,v1,1,1,1,1},{qx+qw,qy+qh,0,u1,v1,1,1,1,1}};
                        drawQuadBatch(v, sizeof(v), ids, sizeof(ids));
                    }
                };
                dq(tbx+4,ty,lw,bh,cL,false); dq(tbx+4+lw,ty,midW,bh,cM,true); dq(tbx+4+lw+midW,ty,rw,bh,cR,false);
                if (paneTitleFont) {
                    float toX, toY;
                    float tx = tbx+4+lw+4;
                    if (getTextOffset(prof, toX, toY)) { tx += toX; }
                    const bool shellPane = shellSkin;
                    if (shellPane) {
                        // Shell panes (ShellPaneProfile): black title text
                        // centered in the pane width, sitting just below the
                        // bright band — matches the reference screenshot.
                        ColorF black{0.02f, 0.02f, 0.02f, 1};
                        float tw = paneTitleFont->measure(ctl->text.c_str()).x;
                        paneTitleFont->render(ctl->text.c_str(), tbx + (tbw - tw) * 0.5f,
                                     y + ((float)cL.h - (float)paneTitleFont->charHeight) * 0.5f, black, 1.0f);
                    } else {
                        const float titleY = ty + (bh - (float)paneTitleFont->charHeight) * 0.5f;
                        paneTitleFont->render(ctl->text.c_str(), tx, titleY, txc, 1.0f);
                    }
                }
            }
        } else if (!ctl->text.empty()) {
            // Title tab: 2 cells = top row (left cap), bottom row (fill). Right cap = left cap flipped.
            if (tabTex && tabTex->loaded && tabCells && tabCells->size() >= 2) {
                auto& cL = (*tabCells)[0]; // left cap cell
                auto& cF = (*tabCells)[1]; // fill cell
                float th = (float)cL.h; // use cell height (28), not full texture height (58)
                float lw = (float)cL.w, midW = tbw - lw * 2;
                if (midW < 0) midW = 0;
                // Left cap at native cell size
                r.drawTexturedRectUV({tbx, y, 0}, {tbx + lw, y + th, 0}, tabTex->id,
                    (float)cL.x/tabTex->width, (float)cL.y/tabTex->height,
                    (float)(cL.x+cL.w)/tabTex->width, (float)(cL.y+cL.h)/tabTex->height);
                // Right cap (left cap flipped horizontally)
                r.drawTexturedRectUV({tbx + tbw - lw, y, 0}, {tbx + tbw, y + th, 0}, tabTex->id,
                    (float)(cL.x+cL.w)/tabTex->width, (float)cL.y/tabTex->height,
                    (float)cL.x/tabTex->width, (float)(cL.y+cL.h)/tabTex->height);
                // Middle fill stretched to cell height
                r.drawTexturedRectUV({tbx + lw, y, 0}, {tbx + lw + midW, y + th, 0}, tabTex->id,
                    (float)cF.x/tabTex->width, (float)cF.y/tabTex->height,
                    (float)(cF.x+cF.w)/tabTex->width, (float)(cF.y+cF.h)/tabTex->height);
                if (paneTitleFont) {
                    const bool shellPane2 = shellSkin;
                    if (shellPane2) {
                        // Shell panes: black title centered below the band
                        ColorF black{0.02f, 0.02f, 0.02f, 1};
                        float tw = paneTitleFont->measure(ctl->text.c_str()).x;
                        paneTitleFont->render(ctl->text.c_str(), tbx + (tbw - tw) * 0.5f,
                                     y + (th - (float)paneTitleFont->charHeight) * 0.5f, black, 1.0f);
                    } else {
                        float tx = tbx + lw + 4;
                        float titleY = y + (th - (float)paneTitleFont->charHeight) * 0.5f;
                        float toX, toY;
                        if (getTextOffset(prof, toX, toY)) { tx += toX; titleY += toY; }
                        paneTitleFont->render(ctl->text.c_str(), tx, titleY, txc, 1.0f);
                    }
                }
            } else if (tabTex && tabTex->loaded) {
                float th = (float)tabTex->height;
                r.drawTexturedRect({tbx, y, 0}, {tbx + tbw, y + th, 0}, tabTex->id);
                if (font) {
                    font = getProfileFont(prof);
                    const bool shellPane3 = shellSkin;
                    if (shellPane3) {
                        ColorF black{0.02f, 0.02f, 0.02f, 1};
                        float tw = font->measure(ctl->text.c_str()).x;
                        font->render(ctl->text.c_str(), tbx + (tbw - tw) * 0.5f,
                                     y + (th - (float)font->charHeight) * 0.5f, black, 1.0f);
                    } else {
                        float tx = tbx + 8, ty = y + 2;
                        float toX, toY;
                        if (getTextOffset(prof, toX, toY)) { tx += toX; ty += toY; }
                        font->render(ctl->text.c_str(), tx, ty, txc, 1.0f);
                    }
                }
            } else if (font) {
                font->render(ctl->text.c_str(), tbx + 6, y + 4, txc, 1.5f);
            }
        }
    } else if (cn == "ShellTabButton" || cn == "GuiTabPageCtrl") {
        // For GuiTabPageCtrl (content pane): only render if it's the selected tab page
        if (cn == "GuiTabPageCtrl") {
            // Find parent tab group and check if this page is the active one
            GuiControl* parent = ctl->parent;
            bool isSelected = false;
            if (parent && parent->selectedTab >= 0) {
                int pageIdx = 0;
                for (auto* sib : parent->children) {
                    if (sib->className == "GuiTabPageCtrl") {
                        if (sib == ctl) {
                            isSelected = (pageIdx == parent->selectedTab);
                            break;
                        }
                        pageIdx++;
                    }
                }
            }
            if (!isSelected) {
                return; // skip children too — page content hidden
            }
        }
        ColorF fc{0.25f,0.25f,0.32f,1}, txc{1,1,1,1};
        std::string bmp, bmpBase;
        float textOfsX = 4, textOfsY = 0;
        std::string justify = "left";
        auto* prof = getProfile(ctl->profileName);
        // Tab buttons created dynamically may not have a profile — fall back to parent's
        if (!prof && ctl->parent) prof = getProfile(ctl->parent->profileName);
        Font* tabFont = prof ? getProfileFont(prof) : font;
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fc);
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), txc);
            auto bi = prof->fields.find("bitmap"); if (bi != prof->fields.end()) bmp = bi->second.toString();
            auto bbi = prof->fields.find("bitmapBase"); if (bbi != prof->fields.end()) bmpBase = bbi->second.toString();
            auto toi = prof->fields.find("textOffset"); if (toi != prof->fields.end()) sscanf(toi->second.toString().c_str(), "%f %f", &textOfsX, &textOfsY);
            auto ji = prof->fields.find("justify"); if (ji != prof->fields.end()) justify = ji->second.toString();
        }
        if (cn == "ShellTabButton") {
            // Settings navigation tabs share the typography and color of the
            // DONE button in their parent shell pane.
            if (auto* doneProfile = getProfile("ShellButtonProfile")) {
                tabFont = getProfileFont(doneProfile);
                auto color = doneProfile->fields.find("fontColor");
                if (color != doneProfile->fields.end()) parseColor(color->second.toString(), txc);
            }
        } else {
        }
        Texture* tabTex = nullptr;
        auto loadTex = [&](const std::string& p) { tabTex = t2Bitmap(r, p); };
        if (!bmpBase.empty()) loadTex(bmpBase);
        if (!bmp.empty() && !tabTex) loadTex(bmp);
        if (cn == "ShellTabButton") {
            // Tab buttons owned by a tab GROUP are rendered by the group
            // itself (authentic bitmap-array slicing + centered labels).
            // Drawing the raw atlas here would smear all six piece bands
            // across the button extent.
            if (ctl->parent && (ctl->parent->className == "ShellTabGroupCtrl" ||
                                ctl->parent->className == "GuiTabBookCtrl"))
                return;
            // Tab button: determine selected state from parent tab group
            bool isSelected = ctl->selected || ctl->checked;
            if (!isSelected && ctl->parent && ctl->parent->selectedTab >= 0) {
                int btnIdx = 0;
                for (auto* sib : ctl->parent->children) {
                    if (sib->className == "ShellTabButton") {
                        if (sib == ctl) { isSelected = (btnIdx == ctl->parent->selectedTab); break; }
                        btnIdx++;
                    }
                }
            }
            // Try to load bitmapBase with state suffixes (_rol for hover, _act for pressed)
            Texture* stateTex = nullptr;
            if (!bmpBase.empty()) {
                auto tryBmpBase = [&](const std::string& suffix) -> Texture* { return t2Bitmap(r, bmpBase + suffix); };
                if (ctl->hovered) stateTex = tryBmpBase("_rol");
                if (!stateTex && ctl->menuOpen) stateTex = tryBmpBase("_act");
                if (!stateTex) stateTex = tabTex; // fallback to base texture
            }
            // Side tab (OptionsDlg-style vertical tab stack). The native
            // Settings side tabs use the same bitmap-array shell button art as
            // the other stock shell buttons. Use the engine's native cell
            // detection and state ordering rather than hand-slicing a PNG.
            {
                float tw = ctl->extentX;
                float th = ctl->extentY;
                // shll_tabbutton (102x123): 3 pieces (left cap, middle, right
                // cap) as rows by 3 states (normal, hot, selected) as columns,
                // 34x41 cells. The right cap carries the bar that joins the tab
                // to the pane's C frame: a dark tail normally, bright when hot
                // or selected.
                Texture* tabArt = t2Bitmap(r, "gui/shll_tabbutton");
                if (tabArt && tabArt->loaded && tabArt->width == 102 && tabArt->height == 123) {
                    const int state = (isSelected || ctl->hovered) ? 1 : 0; // the bright bar; column 2 is the pressed art
                    // Rows are separate arrays: the left cap and middle cells
                    // are 18 wide, the right cap (the bar) 34 wide; all 41 tall.
                    constexpr float capW = 18.0f, barW = 34.0f, chh = 41.0f;
                    const float drawnY = y + (th - chh) * 0.5f;
                    const float midW = std::max(0.0f, tw - capW - barW);
                    // Sample half a texel inside each cell so the linear filter
                    // does not pull in the neighbouring state's glow column.
                    drawTexRegion(r, tabArt, state * capW, 0, capW - 0.5f, chh, x, drawnY, capW, chh);
                    drawTexRegion(r, tabArt, state * capW + 0.5f, chh, capW - 1.0f, chh, x + capW, drawnY, midW, chh);
                    drawTexRegion(r, tabArt, state * barW + 0.5f, chh * 2, barW - 1.0f, chh, x + tw - barW, drawnY, barW, chh);
                } else {
                    r.drawRectFill({x, y, 0}, {x + tw, y + th, 0},
                                   isSelected ? ColorF{0.2f, 0.7f, 0.65f, 1}
                                              : ColorF{0.05f, 0.35f, 0.32f, 1});
                }
            }
            if (tabFont && !ctl->text.empty()) {
                const float textWidth = tabFont->measure(ctl->text.c_str()).x;
                const float availableTextWidth = std::max(0.0f, ctl->extentX - 34.0f - 8.0f);
                const float textScale = textWidth > availableTextWidth && textWidth > 0.0f
                    ? availableTextWidth / textWidth : 1.0f;
                const float drawnTextWidth = textWidth * textScale;
                float tx2 = x + textOfsX;
                if (cn == "ShellTabButton" || justify == "center")
                    tx2 = x + (ctl->extentX - 34.0f - drawnTextWidth) * 0.5f + 5.0f; // centred on the art, left of the bar
                else if (justify == "right")
                    tx2 = x + ctl->extentX - drawnTextWidth - textOfsX;
                float ty2 = y + (ctl->extentY - (float)tabFont->charHeight * textScale) * 0.5f + textOfsY;
                tabFont->render(ctl->text.c_str(), tx2, ty2, txc, textScale);
            }
        } else {
            // GuiTabPageCtrl (selected content pane): draw dark background and content
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.12f,0.12f,0.15f,1});
            // Thin border at top to separate from tab bar
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + 1, 0}, {0.3f,0.3f,0.4f,0.5f});
            if (tabFont && !ctl->text.empty()) {
                float tx2 = x + textOfsX;
                float ty2 = y + textOfsY;
                tabFont->render(ctl->text.c_str(), tx2, ty2, txc, 1.0f);
            }
        }
    } else if (cn == "GuiPopUpMenuCtrl") {
        if (scriptClassOf(ctl) == "GuiCommanderMapPopupMenu") {
            if (ctl->menuOpen && !ctl->menuItems.empty()) s_openPopups.push_back(ctl);
            return;
        }
        ColorF fc{0.25f,0.25f,0.3f,1}, txc{0.6f,0.9f,1,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fc);
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), txc);
        }
        // Closed popup: T2 renders a slim pulldown button vertically centered
        // in the control extent, with horizontally centered value text.
        // The retail art carries ~8px of glow margin per side, so the visible
        // button sits inset from the control's extent (labels abut it).
        const float inset = std::min(8.0f, ctl->extentX * 0.25f);
        const float bx = x + inset, bw = ctl->extentX - inset * 2.0f;
        float slimH = 20.0f;
        float slimY = y + (ctl->extentY - slimH) * 0.5f;
        // shll_pulldown.png is a T2 bitmap array: band 0 = left cap, band 1 =
        // middle fill (5 states each), band 2 = arrow button + right cap
        // (3 states). Cells are drawn at native height, centred on the control;
        // the art carries its own light rim and glow margin.
        {
            Texture* pdTex = nullptr;
            const std::vector<T2Cell>* pc = t2SkinArray(r, "shll_pulldown.png", pdTex);
            if (pc && pdTex && pc->size() >= 13) {
                const int st = ctl->menuOpen ? 2 : (ctl->hovered ? 1 : 0);
                const T2Cell& cl = (*pc)[st];
                const T2Cell& cm = (*pc)[5 + st];
                const T2Cell& cr = (*pc)[10 + st];
                const float ch = (float)cl.h;
                const float cy = y + (ctl->extentY - ch) * 0.5f;
                const float tw = (float)pdTex->width, th = (float)pdTex->height;
                auto cell = [&](const T2Cell& c, float dx, float dw) {
                    if (dw <= 0) return;
                    r.drawTexturedRectUV({dx, cy, 0}, {dx + dw, cy + ch, 0}, pdTex->id,
                        c.x / tw, c.y / th, (c.x + c.w) / tw, (c.y + c.h) / th);
                };
                const float rx = x + ctl->extentX - (float)cr.w;
                cell(cl, x, (float)cl.w);
                cell(cm, x + cl.w, rx - (x + cl.w));
                cell(cr, rx, (float)cr.w);
            } else if (!drawShellNinePatch(r, "shll_pulldown", bx, slimY, bw, slimH)) {
                r.drawRectFill({bx, slimY, 0}, {bx + bw, slimY + slimH, 0}, fc);
            }
        }
        Font* popFont = prof ? getProfileFont(prof) : font;
        if (popFont && !ctl->text.empty()) {
            // Horizontally centered; truncate with "..." when too wide for the arrow area
            std::string txt = ctl->text;
            float maxW = bw - 24.0f;
            if (popFont->measure(txt.c_str()).x > maxW) {
                while (txt.size() > 1 && popFont->measure((txt + "...").c_str()).x > maxW)
                    txt.pop_back();
                txt += "...";
            }
            float tx = bx + 8.0f + (maxW - popFont->measure(txt.c_str()).x) * 0.5f;
            popFont->render(txt.c_str(), tx, slimY + (slimH - (float)popFont->charHeight) * 0.5f, txc, 1.0f, true);
        }
        // Dropdown list when open — drawn in the top-most post pass so later
        // siblings/overlays don't paint over it.
        if (ctl->menuOpen && !ctl->menuItems.empty())
            s_openPopups.push_back(ctl);
    } else if (cn == "GuiScrollCtrl") {
        // A scroll ctrl nested directly inside another scroll ctrl acts as the
        // T2 VirtualScrollCtrl: a transparent overlay that draws only its own
        // scrollbars over the parent's already-painted content, rather than
        // painting an opaque fill that would hide it.
        bool isVirtualScroll = ctl->parent && ctl->parent->className == "GuiScrollCtrl";
        ColorF sc{0.18f,0.18f,0.22f,1};
        auto* prof = getProfile(ctl->profileName);
        if (prof) { auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), sc); }
        // GuiScrollCtrl::onRender fills only for an opaque profile.
        bool opaque = false;
        if (prof) { auto oi = prof->fields.find("opaque"); if (oi != prof->fields.end()) opaque = oi->second.toBool(); }
        if (!isVirtualScroll && opaque)
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, sc);

        // GuiScrollCtrl::computeSizes: the content control fills the area
        // inside the scroll (less a shown scrollbar), so its children follow
        // the scroll's size by their sizing modes.
        for (GuiControl* child : ctl->children) {
            if (!child || child->className != "GuiScrollContentCtrl") continue;
            const bool vBar = scrollBarShown(ctl->vScrollBarMode, ctl->contentH > ctl->extentY);
            const bool hBar = scrollBarShown(ctl->hScrollBarMode, ctl->contentW > ctl->extentX);
            const bool commanderScroll = ctl->name == "CommanderTreeContainer";
            // The retail circuit starts four pixels inside the scroll
            // frame; its script places that frame four pixels offscreen.
            const int cx = commanderScroll ? 4 : (int)child->posX;
            const int cy = commanderScroll ? 4 : (int)child->posY;
            const int innerW = (int)ctl->extentX - cx - (vBar ? 20 : 0);
            const int bottomInset = isLobbyChatScroll(ctl) ? cy : 0;
            const int innerH = (int)ctl->extentY - cy - bottomInset - (hBar ? 20 : 0);
            if (cx != child->posX || cy != child->posY ||
                innerW != (int)child->extentX || innerH != (int)child->extentY)
                GuiRenderer::resizeControl(child, cx, cy, innerW, innerH);
        }

        // Save old content height to detect if user was at bottom
        float oldContentH = ctl->contentH;
        computeContentExtent(ctl);

        // Auto-scroll: if at bottom (scrollY=0), stay at bottom as new content arrives
        if (oldContentH > 0 && ctl->scrollY < 1.0f)
            ctl->scrollY = 0;

        // Clamp scroll: scrollY=0 = bottom (newest), scrollY=maxScroll = top (oldest)
        float maxScroll = ctl->contentH - ctl->extentY;
        if (maxScroll < 0) maxScroll = 0;
        if (ctl->scrollY > maxScroll) ctl->scrollY = maxScroll;
        if (ctl->scrollY < 0) ctl->scrollY = 0;

        // Set up clip rect for children
        ClipRect childClip = {x, y, ctl->extentX, ctl->extentY};
        bool useScissor = false;
        const GuiScissorState savedScissor;
        if (clip) {
            // Intersect with existing clip
            float cx = (x > clip->x) ? x : clip->x;
            float cy = (y > clip->y) ? y : clip->y;
            float cxe = (x + ctl->extentX < clip->x + clip->w) ? x + ctl->extentX : clip->x + clip->w;
            float cye = (y + ctl->extentY < clip->y + clip->h) ? y + ctl->extentY : clip->y + clip->h;
            if (cxe > cx && cye > cy) {
                childClip = {cx, cy, cxe - cx, cye - cy};
                useScissor = true;
            }
        } else {
            useScissor = true;
        }
        if (useScissor) {
            // Children are batched: flush what precedes the clip, then clip
            // in drawable pixels.
            r.flushSpriteBatch();
            int sx, sy, sw, sh;
            guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight,
                                childClip.x, childClip.y, childClip.w, childClip.h, sx, sy, sw, sh);
            glEnable(GL_SCISSOR_TEST);
            glScissor(sx, sy, sw, sh);
        }

        // Render children at normal positions (each control uses scrollY directly).
        // Nested scroll controls (VirtualScrollCtrl overlays) are drawn last so
        // their scrollbars paint OVER sibling content instead of under it.
        for (auto* child : ctl->children)
            if (!(child->className == "GuiScrollCtrl" && child->parent == ctl))
                renderControlRec(gr, child, canvas, 0, 0, &childClip);
        for (auto* child : ctl->children)
            if (child->className == "GuiScrollCtrl" && child->parent == ctl)
                renderControlRec(gr, child, canvas, 0, 0, &childClip);

        // Restore scissor
        if (useScissor) {
            r.flushSpriteBatch();
            savedScissor.restore();
        }

        // Scrollbar (T2 shell skin): arrow buttons + 3-piece track + 3-piece
        // thumb + scale corner, matching Tribes 2's ShellScrollCtrl draw order
        // and exact geometry. Control-local layout with glow g=4, thickness=16,
        // arrowLen=16:
        //   upArrowRect  = (extX-20, 4, 16, 16)
        //   downArrowRect= (extX-20, extY-20-(hasH?17:0), 16, 16)
        //   the 24x24 arrow bitmap cells render at arrowRect.point - (g,g), so
        //   they sit flush against the control's top/bottom edges
        //   track: top piece at (extX-20, 20), center stretches down to the
        //   down arrow, bottom piece at downArrowRect.y (later covered by the
        //   down button); horizontal mirrored (track = ex-g-thickness = 20px).
        float maxScrollX = ctl->contentW - ctl->extentX;
        bool hasV = scrollBarShown(ctl->vScrollBarMode, maxScroll > 0);
        bool hasH = scrollBarShown(ctl->hScrollBarMode, maxScrollX > 0);
        const ScrollTex& vField = getScrollTex(r, "shll_scroll_vertfield.png");
        const ScrollTex& vBar = getScrollTex(r, "shll_scroll_vertbar.png");
        const ScrollTex& vBtn = getScrollTex(r, "shll_scroll_vertbuttons.png");
        const ScrollTex& hField = getScrollTex(r, "shll_scroll_horzfield.png");
        const ScrollTex& hBar = getScrollTex(r, "shll_scroll_horzbar.png");
        const ScrollTex& hBtn = getScrollTex(r, "shll_scroll_horzbuttons.png");
        const ScrollTex& scale = getScrollTex(r, "shll_scroll_scale.png");
        const float g = 4.0f;
        if (hasV) {
            float thickness = vField.cell(1, 0) ? (float)vField.cell(1, 0)->w : 16.0f;
            float btnS = vBtn.cell(0, 0) ? (float)vBtn.cell(0, 0)->w : thickness + 8.0f;
            float arrowLen = btnS - 2.0f * g;
            float trackX = x + ctl->extentX - g - thickness;
            float btnX = trackX - g;
            float downArrowY = ctl->extentY - g - arrowLen - (hasH ? thickness + 1.0f : 0.0f);
            float topH = vField.cell(0, 0) ? (float)vField.cell(0, 0)->h : 4.0f;
            float botH = vField.cell(2, 0) ? (float)vField.cell(2, 0)->h : 4.0f;

            // Up arrow flush at the top, then the 3-piece track.
            if (vBtn.tex) drawT2Cell(r, vBtn, 0, maxScroll > 0 ? 0 : 3, btnX, y, btnS, btnS);
            drawT2Cell(r, vField, 0, 0, trackX, y + g + arrowLen, thickness, topH);
            float midY = y + g + arrowLen + topH;
            float midH = downArrowY - arrowLen - topH - botH;
            if (midH > 0) drawT2Cell(r, vField, 1, 0, trackX, midY, thickness, midH);
            drawT2Cell(r, vField, 2, 0, trackX, y + downArrowY, thickness, botH);

            // Thumb: T2 sizes it max(base 6, view/content * trackLen) and glows
            // 4px past the track on every side (24-wide cells).
            float thumbFrac = ctl->contentH > 0 ? ctl->extentY / ctl->contentH : 1.0f;
            float capT = vBar.cell(0, 0) ? (float)vBar.cell(0, 0)->h : 7.0f;
            float capB = vBar.cell(2, 0) ? (float)vBar.cell(2, 0)->h : 7.0f;
            float trackTop = g + arrowLen;
            float trackLen = downArrowY - trackTop;
            float baseThumb = capT + capB - 2.0f * g;
            if (baseThumb < 6) baseThumb = 6;
            float thumbH = thumbFrac * trackLen;
            if (thumbH < baseThumb) thumbH = baseThumb;
            if (thumbH > trackLen) thumbH = trackLen;
            if (maxScroll > 0 && vBar.tex) {
                float scrollPath = ctl->scrollY / maxScroll;
                if (scrollPath < 0) scrollPath = 0;
                if (scrollPath > 1) scrollPath = 1;
                // Console and lobby chat count from the newest line at the bottom.
                std::function<bool(GuiControl*)> hasConsoleChild = [&](GuiControl* c) {
                    for (auto* ch : c->children) {
                        if (ch->className.find("Console") != std::string::npos) return true;
                        if (hasConsoleChild(ch)) return true;
                    }
                    return false;
                };
                if (isLobbyChatScroll(ctl) || hasConsoleChild(ctl)) scrollPath = 1.0f - scrollPath;
                float thumbW = vBar.cell(0, 0) ? (float)vBar.cell(0, 0)->w : thickness + 8.0f;
                float thumbPos = trackTop + scrollPath * (trackLen - thumbH);
                if (thumbPos < trackTop) thumbPos = trackTop;
                if (thumbPos + thumbH > downArrowY) thumbPos = downArrowY - thumbH;
                float midHt = thumbH - capT - capB + 2.0f * g;
                drawT2Cell(r, vBar, 0, 0, btnX, y + thumbPos - g, thumbW, capT);
                if (midHt > 0) drawT2Cell(r, vBar, 1, 0, btnX, y + thumbPos - g + capT, thumbW, midHt);
                drawT2Cell(r, vBar, 2, 0, btnX, y + thumbPos - g + capT + midHt, thumbW, capB);
            }

            // Down arrow last so it covers the track's bottom edge.
            if (vBtn.tex) drawT2Cell(r, vBtn, 1, maxScroll > 0 ? 0 : 3, btnX, y + downArrowY - g, btnS, btnS);
        }
        // Horizontal scrollbar: left/right arrows + 3-piece track + 3-piece thumb.
        if (hasH) {
            if (maxScrollX < 0) maxScrollX = 0;
            ctl->scrollX = (ctl->scrollX < 0) ? 0 : ctl->scrollX;
            if (ctl->scrollX > maxScrollX) ctl->scrollX = maxScrollX;
            float thickness = hField.cell(1, 0) ? (float)hField.cell(1, 0)->h : 16.0f;
            float btnS = hBtn.cell(0, 0) ? (float)hBtn.cell(0, 0)->h : thickness + 8.0f;
            float arrowLen = btnS - 2.0f * g;
            float trackY = ctl->extentY - g - thickness - 1.0f;
            float rightArrowX = ctl->extentX - g - (hasV ? thickness : 0.0f) - arrowLen;
            float trackL = g + arrowLen;
            float leftW = hField.cell(0, 0) ? (float)hField.cell(0, 0)->w : 4.0f;
            float rightW = hField.cell(2, 0) ? (float)hField.cell(2, 0)->w : 4.0f;
            float btnY = y + trackY - g;

            // Left arrow flush at the left, then the 3-piece track.
            if (hBtn.tex) drawT2Cell(r, hBtn, 0, maxScrollX > 0 ? 0 : std::min(3, hBtn.states - 1), x, btnY, btnS, btnS);
            drawT2Cell(r, hField, 0, 0, x + trackL, y + trackY, leftW, thickness);
            float midX = x + trackL + leftW;
            float midW = rightArrowX - arrowLen - leftW - rightW;
            if (midW > 0) drawT2Cell(r, hField, 1, 0, midX, y + trackY, midW, thickness);
            drawT2Cell(r, hField, 2, 0, x + rightArrowX, y + trackY, rightW, thickness);

            // Thumb: size = max(base 6, view/content * trackLen), scrollX=0 = left.
            float thumbFrac = ctl->contentW > 0 ? ctl->extentX / ctl->contentW : 1.0f;
            float capL = hBar.cell(0, 0) ? (float)hBar.cell(0, 0)->w : 7.0f;
            float capR = hBar.cell(2, 0) ? (float)hBar.cell(2, 0)->w : 7.0f;
            float trackLen = rightArrowX - trackL;
            float baseThumb = capL + capR - 2.0f * g;
            if (baseThumb < 6) baseThumb = 6;
            float thumbW = thumbFrac * trackLen;
            if (thumbW < baseThumb) thumbW = baseThumb;
            if (thumbW > trackLen) thumbW = trackLen;
            if (maxScrollX > 0 && hBar.tex) {
                float scrollPath = ctl->scrollX / maxScrollX;
                if (scrollPath < 0) scrollPath = 0;
                if (scrollPath > 1) scrollPath = 1;
                float thumbPos = trackL + scrollPath * (trackLen - thumbW);
                if (thumbPos < trackL) thumbPos = trackL;
                if (thumbPos + thumbW > rightArrowX) thumbPos = rightArrowX - thumbW;
                float thumbH = hBar.cell(0, 0) ? (float)hBar.cell(0, 0)->h : thickness + 8.0f;
                float midW2 = thumbW - capL - capR + 2.0f * g;
                drawT2Cell(r, hBar, 0, 0, x + thumbPos - g, btnY, capL, thumbH);
                if (midW2 > 0) drawT2Cell(r, hBar, 1, 0, x + thumbPos - g + capL, btnY, midW2, thumbH);
                drawT2Cell(r, hBar, 2, 0, x + thumbPos - g + capL + midW2, btnY, capR, thumbH);
            }

            // Right arrow last, then the scale corner (T2 scale.png) joining the
            // two bars at the bottom-right.
            if (hBtn.tex) drawT2Cell(r, hBtn, 1, maxScrollX > 0 ? 0 : std::min(3, hBtn.states - 1), x + rightArrowX - g, btnY, btnS, btnS);
            if (hasV && scale.tex) {
                const T2Cell* cc = scale.cell(0, 3);
                if (cc) drawT2Cell(r, scale, 0, 3, x + rightArrowX + arrowLen - g, btnY, (float)cc->w, (float)cc->h);
            }
        }
        return; // Don't do default child rendering below
    } else if (cn == "GuiServerBrowser") {
        // Server browser: a column header and one row per server. With the stock browser's header bitmap this
        // is the retail look: rows straight on the pane (no fill), the profile's font and colours, and the
        // shll_bar art behind the hovered and selected rows.
        const std::string headerBitmap = GuiShared::field(*ctl, "headerBitmap");
        const bool retail = !headerBitmap.empty() && !ctl->listColumns.empty();
        ColorF bg{0.15f,0.15f,0.2f,1}, headerBg{0.25f,0.25f,0.35f,1}, altRow{0.18f,0.18f,0.24f,1};
        ColorF selBg{0.3f,0.4f,0.6f,1}, tc{0.9f,0.9f,1,1}, headerTc{1,1,1,1};
        if (!retail) r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, bg);
        float rowH = 18;
        float headerH = 20;
        float availW = ctl->extentX;
        // Sync server list from NetworkManager (avoid O(N^2) — just copy once)
        if (Engine::instance().timer().now() - ctl->sbLastQueryTime > 0.5) {
            ctl->sbLastQueryTime = Engine::instance().timer().now();
            ctl->sbServers = Engine::instance().network().getServerList();
            // The favorites the stock prefs hold: $pref::ServerBrowser::Favorite[i] = name TAB address.
            ctl->sbFavorites.clear();
            if (auto* ts = Engine::instance().script().ts()) {
                const int count = std::clamp(ts->getGlobal("$pref::ServerBrowser::FavoriteCount").toInt(), 0, 512);
                for (int fi = 0; fi < count; ++fi) {
                    const std::string entry = ts->getGlobal("$pref::ServerBrowser::Favorite[" + std::to_string(fi) + "]").toString();
                    const size_t tab = entry.find('\t');
                    if (tab != std::string::npos) ctl->sbFavorites.insert(entry.substr(tab + 1));
                }
            }
        }
        // If no columns defined, set up defaults
        if (ctl->sbColumns.empty()) {
            ctl->sbColumns = {
                {"Name", availW * 0.35f, true},
                {"Map",  availW * 0.25f, true},
                {"Type",  availW * 0.15f, true},
                {"Ping",  availW * 0.1f, true},
                {"Players",  availW * 0.15f, true}
            };
        }
        // The profile's font and its colours: normal, rollover, selected; the mod colours (4-6) and the
        // colours of a server on a different build (7-9).
        auto* prof = getProfile(ctl->profileName);
        Font* rowFont = retail && prof ? getProfileFont(prof) : nullptr;
        if (!rowFont) rowFont = font;
        ColorF pc[10];
        for (auto& c : pc) c = {1, 1, 1, 1};
        if (prof) profileFontColors(prof, pc);
        if (retail) {
            fitServerBrowserColumns(*ctl, availW);
            headerH = drawFancyArrayHeader(r, *ctl, headerBitmap, x, y);
            const std::string rowHeight = GuiShared::field(*ctl, "rowHeight");
            if (!rowHeight.empty() && atof(rowHeight.c_str()) > 0) rowH = (float)atof(rowHeight.c_str());
            // The sort arrow sits at the right of the sorted column's tab.
            if (ctl->sbSortCol >= 0 && ctl->sbSortCol < (int)ctl->listColumns.size()) {
                const std::string arrowBitmap = GuiShared::field(*ctl, "sortArrowBitmap");
                Texture* arrow = t2Bitmap(r, arrowBitmap.empty() ? "gui/shll_sortarrow" : arrowBitmap);
                if (arrow && arrow->loaded) {
                    float ax = x;
                    for (int ci = 0; ci < ctl->sbSortCol; ++ci) ax += ctl->sbColumns[(size_t)ci].width;
                    const float aw = (float)arrow->width, ah = (float)arrow->height;
                    const float left = ax + ctl->sbColumns[(size_t)ctl->sbSortCol].width - aw - 6;
                    const float top = y + (headerH - ah) * 0.5f + 1;
                    // Increasing points up; decreasing is the same art flipped.
                    if (ctl->sbSortInc) r.drawTexturedRectUV({left, top, 0}, {left + aw, top + ah, 0}, arrow->id, 0, 0, 1, 1);
                    else r.drawTexturedRectUV({left, top, 0}, {left + aw, top + ah, 0}, arrow->id, 0, 1, 1, 0);
                }
            }
            // Dragging a column: mark where it will land, and show its label at the pointer.
            if (ctl->sbDragActive && ctl->sbDropCol >= 0) {
                float edge = x;
                for (int ci = 0; ci < ctl->sbDropCol; ++ci) edge += ctl->sbColumns[(size_t)ci].width;
                if (ctl->sbDropCol > ctl->sbPressCol) edge += ctl->sbColumns[(size_t)ctl->sbDropCol].width;
                r.drawRectFill({edge - 1, y, 0}, {edge + 1, y + headerH, 0}, {pc[1].r, pc[1].g, pc[1].b, 1});
                if (ctl->sbPressCol < (int)ctl->sbColumns.size()) {
                    int dmx = 0, dmy = 0;
                    gr->mapMouse(Engine::instance().platform().input().mouseX, Engine::instance().platform().input().mouseY, dmx, dmy);
                    const std::string label = ctl->sbColumns[(size_t)ctl->sbPressCol].name;
                    if (font) font->render(label.c_str(), (float)dmx - 10, y + 1, {pc[1].r, pc[1].g, pc[1].b, 0.9f}, 1.0f);
                }
            }
        } else {
            float hx = x;
            for (size_t ci = 0; ci < ctl->sbColumns.size(); ci++) {
                float cw = ctl->sbColumns[ci].width;
                if (ci == ctl->sbColumns.size() - 1) cw = availW - (hx - x); // last fills remainder
                r.drawRectFill({hx, y, 0}, {hx + cw, y + headerH, 0}, headerBg);
                if (font) {
                    std::string label = ctl->sbColumns[ci].name;
                    if ((int)ci == ctl->sbSortCol) label += ctl->sbSortInc ? " ▲" : " ▼";
                    font->render(label.c_str(), hx + 3, y + 2, headerTc, 1.0f);
                }
                hx += cw;
            }
        }
        // Data rows
        float ry = y + headerH;
        int visRows = (int)((ctl->extentY - headerH) / rowH);
        auto& servers = ctl->sbServers;
        // Sort
        if (ctl->sbSortCol >= 0) {
            // A strict ordering: the direction swaps the operands (not the result), and servers that tie on the
            // column fall back to their address, so equal rows never trade places from one frame to the next.
            const std::string sortKey = serverBrowserColumnKey(*ctl, (size_t)ctl->sbSortCol);
            auto cmp = [](const std::string& sa, const std::string& sb) -> bool {
                // Try numeric comparison first
                char* ea, *eb;
                double da = strtod(sa.c_str(), &ea);
                double db = strtod(sb.c_str(), &eb);
                if (*ea == 0 && *eb == 0 && !sa.empty() && !sb.empty()) return da < db;
                return sa < sb;
            };
            auto columnLess = [&](const NetworkManager::ServerInfo& a, const NetworkManager::ServerInfo& b) {
                const std::string& key = sortKey;
                if (key == "Name") return cmp(a.name, b.name);
                if (key == "Map") return cmp(a.map, b.map);
                if (key == "Type" || key == "GameType") return cmp(a.gameType, b.gameType);
                if (key == "Ping") return a.ping < b.ping;
                if (key == "Players" || key == "PlayersBots")
                    return a.numPlayers != b.numPlayers ? a.numPlayers < b.numPlayers : a.maxPlayers < b.maxPlayers;
                if (key == "Rules") return cmp(a.mod, b.mod);
                if (key == "Version") return a.build < b.build;
                if (key == "Visibility") return a.highVisibility() < b.highVisibility();
                if (key == "Status") return a.status < b.status;
                if (key == "Cpu") return a.cpuMhz < b.cpuMhz;
                if (key == "Favorite") return ctl->sbFavorites.count(a.addr.toString()) > ctl->sbFavorites.count(b.addr.toString());
                if (key == "Bots") return a.numBots < b.numBots;
                if (key == "Address") return a.addr.toString() < b.addr.toString();
                if (key == "Password") return a.password < b.password;
                if (key == "Tournament") return a.tournament < b.tournament;
                return cmp(a.name, b.name);
            };
            const bool inc = ctl->sbSortInc;
            std::stable_sort(servers.begin(), servers.end(), [&](const auto& a, const auto& b) {
                if (columnLess(a, b)) return inc;
                if (columnLess(b, a)) return !inc;
                return a.addr.toString() < b.addr.toString();
            });
        }
        int hoverRow = -1;
        {
            int mmx = 0, mmy = 0;
            gr->mapMouse(Engine::instance().platform().input().mouseX, Engine::instance().platform().input().mouseY, mmx, mmy);
            if (mmx >= x && mmx < x + availW && mmy >= y + headerH && mmy < y + ctl->extentY && !ctl->sbDragActive)
                hoverRow = (int)((mmy - (y + headerH)) / rowH);
        }
        Texture* barActive = retail ? r.loadTexture("textures/gui/shll_bar_act.png") : nullptr;
        Texture* barRollover = retail ? r.loadTexture("textures/gui/shll_bar_rol.png") : nullptr;
        int scrollOff = (int)(ctl->scrollY / rowH);
        for (int i = scrollOff; i < (int)servers.size() && (i - scrollOff) < visRows; i++, ry += rowH) {
            const bool sel = (i == ctl->sbSelected);
            const bool hover = retail && (i - scrollOff) == hoverRow;
            if (!retail) {
                r.drawRectFill({x, ry, 0}, {x + availW, ry + rowH, 0}, sel ? selBg : ((i & 1) ? altRow : bg));
            } else if (sel || hover) {
                Texture* bar = sel ? barActive : barRollover;
                const float barH = bar && bar->loaded ? std::min((float)bar->height, rowH) : rowH;
                const float by = ry + (rowH - barH) * 0.5f;
                if (bar && bar->loaded) r.drawTexturedRect({x, by, 0}, {x + availW, by + barH, 0}, bar->id);
                else r.drawRectFill({x, ry, 0}, {x + availW, ry + rowH, 0}, sel ? ColorF{0.1f, 0.5f, 0.4f, 1} : ColorF{0.1f, 0.3f, 0.3f, 1});
            }
            // Text colour: the profile's normal / rollover / selected; a server on another build is greyed.
            const bool otherBuild = retail && servers[i].build != T2Version::build();
            const int shade = sel ? 2 : hover ? 1 : 0;  // normal, rollover, selected
            ColorF rowColor = otherBuild ? pc[7 + shade] : (shade == 0 ? pc[0] : shade == 1 ? pc[1] : pc[3]);
            if (!retail) rowColor = tc;
            float rx = x;
            char buf[256];
            for (size_t ci = 0; ci < ctl->sbColumns.size(); ci++) {
                float cw = ctl->sbColumns[ci].width;
                if (ci == ctl->sbColumns.size() - 1 && !retail) cw = availW - (rx - x);
                std::string val;
                const std::string key = serverBrowserColumnKey(*ctl, ci);
                if (key == "Name") val = servers[i].name;
                else if (key == "Map") val = servers[i].map;
                else if (key == "Type" || key == "GameType") val = servers[i].gameType;
                else if (key == "Ping") { snprintf(buf, sizeof(buf), "%d", servers[i].ping); val = buf; }
                else if (key == "Players") { snprintf(buf, sizeof(buf), "%d/%d", servers[i].numPlayers, servers[i].maxPlayers); val = buf; }
                else if (key == "PlayersBots") {
                    snprintf(buf, sizeof(buf), "%d/%d (%d)", servers[i].numPlayers, servers[i].maxPlayers, servers[i].numBots);
                    val = buf;
                }
                else if (key == "Rules") val = servers[i].mod;
                else if (key == "Version") { snprintf(buf, sizeof(buf), "%u", servers[i].build); val = buf; }
                else if (key == "Visibility") val = servers[i].highVisibility() ? "DISTANCE" : "SPEED";
                else if (key == "Cpu") { if (servers[i].cpuMhz) { snprintf(buf, sizeof(buf), "%u", (unsigned)servers[i].cpuMhz); val = buf; } }
                else if (key == "Favorite") {
                    if (ctl->sbFavorites.count(servers[i].addr.toString())) {
                        Texture* star = r.loadTexture(((sel || hover) ? "textures/gui/shll_icon_favorite_hi.png" : "textures/gui/shll_icon_favorite.png"));
                        if (star && star->loaded) {
                            const float h = std::min((float)star->height, rowH - 1.0f);
                            const float w = star->width * (h / star->height);
                            r.drawTexturedRect({rx + 2, ry + (rowH - h) * 0.5f, 0}, {rx + 2 + w, ry + (rowH - h) * 0.5f + h, 0}, star->id);
                        }
                    }
                }
                else if (key == "Status") {
                    // The status icons the server's flags show: dedicated, passworded, Linux (penguin), tournament.
                    struct Icon { uint8_t bit; const char* texture; bool hasHighlight; };
                    float ix = rx + 2;
                    for (const Icon& icon : {Icon{0x01, "dedicated", true}, Icon{0x02, "passworded", true},
                                             Icon{0x04, "penguin", false}, Icon{0x08, "tourney", true}}) {
                        if (!(servers[i].status & icon.bit)) continue;
                        // The _hi art is the highlighted (rollover / selected) variant; the penguin has none.
                        const std::string base = std::string("textures/gui/shll_icon_") + icon.texture;
                        const bool highlighted = icon.hasHighlight && (sel || hover);
                        Texture* tex = r.loadTexture((base + (highlighted ? "_hi.png" : ".png")).c_str());
                        if (highlighted && (!tex || !tex->loaded))
                            tex = r.loadTexture((base + ".png").c_str());
                        if (!tex || !tex->loaded) continue;
                        const float h = std::min((float)tex->height, rowH - 1.0f);
                        const float w = tex->width * (h / tex->height);
                        if (ix + w > rx + cw) break;
                        r.drawTexturedRect({ix, ry + (rowH - h) * 0.5f, 0}, {ix + w, ry + (rowH - h) * 0.5f + h, 0}, tex->id);
                        ix += w + 1;
                    }
                }
                else if (key == "Bots") { snprintf(buf, sizeof(buf), "%d", servers[i].numBots); val = buf; }
                else if (key == "Address") val = servers[i].addr.toString();
                else if (key == "Password") val = servers[i].password ? "Yes" : "";
                else if (key == "Tournament") val = servers[i].tournament ? "Yes" : "";
                if (!val.empty() && rowFont) {
                    // A value wider than its column is cut at the column's edge, not drawn over the next.
                    while (!val.empty() && rowFont->measure(val.c_str(), 1.0f).x > cw - 6) val.pop_back();
                    ColorF color = rowColor;
                    // The rules-set column shows the mod in the profile's mod colours.
                    if (retail && key == "Rules" && !otherBuild) color = shade == 0 ? pc[4] : shade == 1 ? pc[5] : pc[6];
                    // The font cell's descent space sits below the glyphs, so the cell's centre is above the text's: +1.
                    rowFont->render(val.c_str(), rx + 3, ry + (rowH - rowFont->charHeight) * 0.5f + 1.0f, color, 1.0f);
                }
                rx += cw;
            }
        }
        // Content height for scroll container
        ctl->contentH = headerH + servers.size() * rowH;
    } else if (cn == "ShellWindowCtrl") {
        // A shell window (the server info window): a translucent body with a teal border, a title tab
        // along the top with its text, and the close button at the tab's right end.
        auto* prof = getProfile(ctl->profileName);
        ColorF border{3 / 255.f, 124 / 255.f, 134 / 255.f, 1};
        ColorF titleColor{5 / 255.f, 5 / 255.f, 5 / 255.f, 1};
        if (prof) {
            auto bi = prof->fields.find("borderColor");
            if (bi != prof->fields.end()) parseColor(bi->second.toString(), border);
            auto fi = prof->fields.find("fontColor");
            if (fi != prof->fields.end()) parseColor(fi->second.toString(), titleColor);
        }
        constexpr float kTitleH = 29.0f, kCloseW = 35.0f;
        const float bw = std::max(1.0f, (float)atof(GuiShared::field(*ctl, "borderWidth", "2").c_str()));
        r.drawRectFill({x, y + kTitleH, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.01f, 0.07f, 0.08f, 0.88f});
        r.drawRectFill({x, y + kTitleH, 0}, {x + bw, y + ctl->extentY, 0}, border);
        r.drawRectFill({x + ctl->extentX - bw, y + kTitleH, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, border);
        r.drawRectFill({x, y + ctl->extentY - bw, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, border);
        Texture* close = GuiShared::field(*ctl, "canClose") == "1"
            ? r.loadTexture("textures/gui/window_close.png", /*clampToEdge=*/true) : nullptr;
        const bool hasClose = close && close->loaded;
        const float right = x + ctl->extentX;
        // The close cell is the right cap, including its cyan background.
        // Drawing the strip underneath would fill its transparent rounded corner.
        const float titleRight = hasClose ? right - kCloseW : right;
        Texture* tab = r.loadTexture("textures/gui/window_titletab.png", /*clampToEdge=*/true);
        if (tab && tab->loaded) {
            // The tab art is 10 wide: its first columns hold the rounded corner, the last are plain and stretch.
            const float half = tab->height * 0.5f;
            r.drawTexturedRectUV({x, y, 0}, {x + 10, y + kTitleH, 0}, tab->id, 0, 0, 1, half / tab->height);
            r.drawTexturedRectUV({x + 10, y, 0}, {titleRight, y + kTitleH, 0}, tab->id, 0.8f, 0, 1, half / tab->height);
        } else {
            r.drawRectFill({x, y, 0}, {titleRight, y + kTitleH, 0}, border);
        }
        Font* titleFont = prof ? getProfileFont(prof) : nullptr;
        if (!titleFont) titleFont = font;
        if (titleFont && !ctl->text.empty())
            titleFont->render(ctl->text.c_str(), x + 14, y + (kTitleH - titleFont->charHeight) * 0.5f, titleColor, 1.0f);
        if (GuiShared::field(*ctl, "resizeWidth") == "1" || GuiShared::field(*ctl, "resizeHeight") == "1") {
            Texture* corner = r.loadTexture("textures/gui/window_corner.png");
            if (corner && corner->loaded)
                r.drawTexturedRect({x + ctl->extentX - corner->width, y + ctl->extentY - corner->height, 0},
                                   {x + ctl->extentX, y + ctl->extentY, 0}, corner->id);
        }
        if (hasClose) {
            int cmx = 0, cmy = 0;
            gr->mapMouse(Engine::instance().platform().input().mouseX, Engine::instance().platform().input().mouseY, cmx, cmy);
            const bool over = cmx >= titleRight && cmx < right && cmy >= y && cmy < y + kTitleH;
            const float cell = over ? 1.0f : 0.0f;  // normal, highlighted (a pressed cell follows)
            // Sample inside the chosen atlas cell so a neighboring state can't fill the curve.
            const float inset = 0.5f / close->width;
            r.drawTexturedRectUV({titleRight, y, 0}, {right, y + kTitleH, 0}, close->id,
                                 cell / 3.0f + inset, 0, (cell + 1.0f) / 3.0f - inset, 1);
        }
    } else if (cn == "GuiScrollContentCtrl") {
        // GuiControl::onRender: only an opaque profile fills the background.
        auto* prof = getProfile(ctl->profileName);
        bool opaque = false;
        ColorF scc{0, 0, 0, 0};
        if (prof) {
            auto oi = prof->fields.find("opaque");
            if (oi != prof->fields.end()) opaque = oi->second.toBool();
            auto fi = prof->fields.find("fillColor");
            if (fi != prof->fields.end()) parseColor(fi->second.toString(), scc);
        }
        if (opaque)
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, scc);
    } else if (cn == "ShellTabFrame") {
        // ShellTabFrame is an open C-shaped frame. The stock art is supplied
        // as separate horizontal and vertical gradient strips; the right
        // edge is intentionally open where the selected side tab meets the
        // pane.
        bool alt = false;
        { auto fit = ctl->fields.find("altColor"); if (fit != ctl->fields.end()) alt = (fit->second == "1"); }
        const char* sfx = alt ? "a" : "";
        const bool horizontalFrame = ctl->profileName == "ShellHorzTabFrameProfile";
        if (horizontalFrame) {
            const std::string basePath = "textures/gui/shll_horztabframe";
            Texture* edgeTex = r.loadTexture((basePath + "gradedge" + sfx + ".png").c_str());
            if (!edgeTex || !edgeTex->loaded)
                edgeTex = r.loadTexture((basePath + "gradedgea.png").c_str());
            Texture* stripTex = r.loadTexture((basePath + "grad" + sfx + ".png").c_str());
            if (!stripTex || !stripTex->loaded)
                stripTex = r.loadTexture((basePath + "grada.png").c_str());
            const float edge = 9.f;
            const float h = std::min(ctl->extentY, 254.f);
            if (edgeTex && edgeTex->loaded)
                drawTexRegion(r, edgeTex, 0, 0, edgeTex->width, edgeTex->width,
                              x, y, ctl->extentX, edge);
            if (stripTex && stripTex->loaded) {
                drawTexRegion(r, stripTex, 0, 0, edge, 254,
                              x, y, edge, h);
                r.drawTexturedRectUV({x + ctl->extentX - edge, y, 0},
                                     {x + ctl->extentX, y + h, 0}, stripTex->id,
                                     1.0f, 0.0f, 0.0f, 1.0f);
            }
        } else {
        const std::string basePath = "textures/gui/shll_horztabframe";
        Texture* vertical = r.loadTexture((basePath + "grad" + sfx + ".png").c_str());
        if (!vertical || !vertical->loaded)
            vertical = r.loadTexture((basePath + "grada.png").c_str());
        Texture* horizontal = r.loadTexture(("textures/gui/shll_tabframegrad" + std::string(sfx) + ".png").c_str());
        if (!horizontal || !horizontal->loaded)
            horizontal = r.loadTexture("textures/gui/shll_tabframegrad.png");
        const float edge = 9.f;
        if (horizontal && horizontal->loaded) {
            drawTexRegion(r, horizontal, 0, 0, horizontal->width, horizontal->height,
                          x, y, ctl->extentX, edge);
            // The bottom bar is the top bar flipped vertically (its rounded
            // end curves the other way).
            r.drawTexturedRectUV({x, y + ctl->extentY - edge, 0}, {x + ctl->extentX, y + ctl->extentY, 0},
                                 horizontal->id, 0.0f, 1.0f, 1.0f, 0.0f);
        }
        // The column joining the two bars is the solid shll_tabframegradedge
        // tile, between the bars so their rounded outer corners stay open.
        Texture* column = r.loadTexture("textures/gui/shll_tabframegradedge.png");
        if (column && column->loaded)
            drawTexRegion(r, column, 0, 0, column->width, column->height,
                          x, y + edge, edge, std::max(0.0f, ctl->extentY - edge * 2));
        }
    } else if (cn == "ShellTabGroupCtrl" || cn == "GuiTabBookCtrl") {
        // Tab group: draw tab buttons along the top, then children below
        const float tabH = 29;
        Font* tabFont = font;
        auto* prof = getProfile(ctl->profileName);
        std::string tabBmpBase;
        ColorF tabTc{0.03f, 0.03f, 0.03f, 1};    // fontColor
        ColorF tabTcHL = tabTc, tabTcSEL = tabTc; // fontColorHL / fontColorSEL
        if (prof) {
            tabFont = getProfileFont(prof);
            auto bbi = prof->fields.find("bitmapBase");
            if (bbi != prof->fields.end()) tabBmpBase = bbi->second.toString();
            auto fci = prof->fields.find("fontColor");
            if (fci != prof->fields.end()) parseColor(fci->second.toString(), tabTc);
            auto fhi = prof->fields.find("fontColorHL");
            if (fhi != prof->fields.end()) parseColor(fhi->second.toString(), tabTcHL);
            auto fsi = prof->fields.find("fontColorSEL");
            if (fsi != prof->fields.end()) parseColor(fsi->second.toString(), tabTcSEL);
        }
        float maxTabW, tabSpacing;
        GuiRenderer::tabLayoutParams(ctl, maxTabW, tabSpacing);
        // Resolve the skin texture for a tab set. T2 tab groups carry named
        // sets (addSet) whose tabs use their own bitmapBase — GameGui.cs puts
        // WARRIOR SETUP in set 1 with gui/shll_horztabbuttonB (the olive
        // variant); set-0 tabs fall back to the profile's bitmapBase.
        std::map<int, Texture*> tabTexCache;
        auto tabTexFor = [&](int setId) -> Texture* {
            auto cit = tabTexCache.find(setId);
            if (cit != tabTexCache.end())
                return cit->second && cit->second->loaded ? cit->second : nullptr;
            std::string base = tabBmpBase;
            auto sit = ctl->tabSets.find(setId);
            if (sit != ctl->tabSets.end() && !sit->second.empty()) base = sit->second;
            Texture* tex = nullptr;
            if (!base.empty()) tex = t2Bitmap(r, base);
            tabTexCache[setId] = tex;
            return tex && tex->loaded ? tex : nullptr;
        };
        // Background for the area below tabs
        r.drawRectFill({x, y + tabH, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.12f, 0.12f, 0.15f, 1});
        // First pass: draw tab backgrounds and text
        float tabX = x + 2;
        for (int ti = 0; ti < (int)ctl->tabs.size(); ti++) {
            // addTab indexes by script id — blank filler tabs (id gaps) aren't drawn
            if (ctl->tabs[ti].text.empty()) continue;
            float textW = tabFont ? tabFont->measure(ctl->tabs[ti].text.c_str()).x : (float)ctl->tabs[ti].text.size() * 9.0f;
            bool sel = (ti == ctl->selectedTab);
            bool hv = ctl->hovered && (ti == ctl->hoveredTab);
            Texture* tabBaseTex = tabTexFor(ctl->tabs[ti].set);
            Texture* tabBaseTexForText = tabBaseTex;
            float tw = maxTabW;
            if (tabBaseTex) {
                // Authentic T2 skin slicing, decoded from the game's own
                // textures.vl2 art (pixel-scanned):
                //
                //   shll_horztabbutton (54x192, green set-0 skin) /
                //   shll_horztabbuttonB (54x96, olive set-1 skin): a grid of
                //     18x32 cells — PIECES are ROWS ([left cap]
                //     [stretchable mid][right cap], each 32px tall, bottom-
                //     aligned art) and STATES are COLUMNS (18px pitch:
                //     normal / hilite / selected). Column 0 caps have no
                //     bright edge; columns 1-2 carry the lit bevel and the
                //     mid strip brightens left-to-right; column 2 adds the
                //     pressed bottom edge. Caps draw at natural cell width —
                //     their transparent lead-in forms the inter-tab gap;
                //     only the flat mid band stretches. Piece bands live in
                //     the first 96px of horztabbutton; its olive second half
                //     mirrors the B skin.
                //
                //   lnch_Tab (54x102) is handled procedurally below — its
                //     column/band layout doesn't slice cleanly.
                float texW = (float)tabBaseTex->width, texH = (float)tabBaseTex->height;
                int texHi = (int)texH;
                // Columns: 0 normal, 1 selected (pressed in: dark inner top,
                // light lower edge, halo), 2 rollover (raised bevel and halo).
                int st = sel ? 1 : (hv ? 2 : 0);
                bool bandLayout = ((int)texW % 3 == 0) && texHi >= 96 && (texHi % 32 == 0);
                if (bandLayout) {
                    float cellW = texW / 3.f;  // 18px state-column pitch
                    float cellH = 32.f;        // piece-band pitch
                    // The art carries a transparent halo margin; glowOffset
                    // widens the drawn tab by that much on each side so the
                    // visible button fills its slot. Cells draw at natural
                    // height, bottom-aligned to the tab bar, and sample half a
                    // texel inside so neighbouring state columns do not bleed.
                    float glow = 7.f;
                    const std::string glowField = GuiShared::field(*ctl, "glowOffset");
                    if (!glowField.empty()) glow = (float)std::atof(glowField.c_str());
                    const float x0 = tabX - glow, totalW = tw + glow * 2.0f;
                    const float dstY = y + tabH - cellH;
                    constexpr float eps = 0.5f;
                    drawTexRegion(r, tabBaseTex, st * cellW, 0, cellW - eps, cellH, x0, dstY, cellW, cellH);
                    const float midDstW = totalW - cellW * 2;
                    if (midDstW > 0)
                        drawTexRegion(r, tabBaseTex, st * cellW + eps, cellH, cellW - eps * 2, cellH,
                                      x0 + cellW, dstY, midDstW, cellH);
                    drawTexRegion(r, tabBaseTex, st * cellW + eps, cellH * 2, cellW - eps, cellH,
                                  x0 + totalW - cellW, dstY, cellW, cellH);
                } else if (texHi % 3 == 0) {
                    // lnch_Tab family: a createBitmapArray skin — three PIECES
                    // (left cap, stretchable middle, right cap carrying the
                    // state dot) by three STATES (normal / hot / selected).
                    std::string skin = tabBmpBase;
                    auto sit = ctl->tabSets.find(ctl->tabs[ti].set);
                    if (sit != ctl->tabSets.end() && !sit->second.empty()) skin = sit->second;
                    if (strncasecmp(skin.c_str(), "gui/", 4) == 0) skin = skin.substr(4);
                    ScrollTex skinTex = getScrollTex(r, skin.c_str());
                    if (skinTex.pieces >= 3) {
                        const T2Cell* capL = skinTex.cell(0, st);
                        const float capW = capL ? (float)capL->w : 16.f;
                        drawT2Cell(r, skinTex, 0, st, tabX, y, capW, tabH);
                        drawT2Cell(r, skinTex, 1, st, tabX + capW, y, tw - capW * 2, tabH);
                        drawT2Cell(r, skinTex, 2, st, tabX + tw - capW, y, capW, tabH);
                    }
                }
            }
            // Tab text — profile color per state (SEL bright, HL on hover)
            if (tabFont && !ctl->tabs[ti].text.empty()) {
                // Band-skin tabs draw 32px tall, bottom-aligned; their visible
                // button spans rows 9..32 of the cell.
                const bool bandTab = tabBaseTexForText && ((int)tabBaseTexForText->width % 3 == 0) &&
                                     tabBaseTexForText->height >= 96 && (tabBaseTexForText->height % 32 == 0);
                const float centerY = bandTab ? y + tabH - 32.0f + 20.5f : y + tabH * 0.5f;
                float ty = std::floor(centerY - (float)tabFont->charHeight * 0.5f);
                const ColorF& tc = sel ? tabTcSEL : (hv ? tabTcHL : tabTc);
                tabFont->render(ctl->tabs[ti].text.c_str(), tabX + (tw - textW) * 0.5f, ty, tc, 1.0f, true);
            }
            tabX += tw + tabSpacing;
        }
        // Render children (tab content below tab bar)
        for (auto* child : ctl->children)
            renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, clip);
        return; // prevent generic children loop below
    } else if (cn.find("Hud") == 0 || cn.find("ShellFieldCtrl") == 0 || cn.find("ShellField") == 0) {
        // T2 shell pane/field frame (shll_field_* nine-piece files)
        if (cn.find("ShellField") == 0) {
            // ShellFieldCtrl draws its profile's bitmapBase nine-piece frame
            // (shll_field for ShellFieldProfile, hud_new_window for the chat
            // HUD's GuiChatBackProfile).
            if (auto* fieldProfile = getProfile(ctl->profileName)) {
                auto base = fieldProfile->fields.find("bitmapBase");
                if (base != fieldProfile->fields.end()) {
                    std::string piece = base->second.toString();
                    if (strncasecmp(piece.c_str(), "gui/", 4) == 0) piece = piece.substr(4);
                    static std::set<std::string> missingBases;
                    if (!drawShellNinePatch(r, piece, x, y, ctl->extentX, ctl->extentY) &&
                        missingBases.insert(piece).second)
                        Console::instance().printf(LogLevel::Warn, "ShellFieldCtrl %s: bitmapBase '%s' not found",
                                                   ctl->name.c_str(), base->second.toString().c_str());
                }
            }
            for (auto* child : ctl->children)
                renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, clip);
            return;
        }
        // HUD controls: transparent background with specific rendering per type
        auto* prof = getProfile(ctl->profileName);
        const auto hideObserverBitmap = [&](std::string_view bitmap) {
            if (bitmap != "gui/hud_mistimer" && bitmap != "gui/hud_new_ping") return false;
            return HudParity::hideObserverHudBitmap(liveObserverHud(Engine::instance()), ctl->name, bitmap);
        };
        ColorF tc{0.8f,0.8f,0.9f,0.9f};
        float fontSize = 12.0f;
        Font* hf = font;
        // HudEnergy/HudDamage/HudHeat/HudBarBaseCtrl: bar display
        if (cn == "HudEnergy" || cn == "HudDamage" || cn == "HudHeat" ||
            cn == "HudCapacitor" || cn == "HudBarBaseCtrl") {
            // HudBarBaseCtrl: the control's bitmap, then the fill in its
            // subRegion (clipped to the extent) in fillColor x opacity, for
            // the value of the control object (its mount with
            // displayMounted).
            auto fieldText = [&](const char* name) { return GuiShared::field(*ctl, name); };
            auto fieldTrue = [&](const char* name) {
                const std::string v = fieldText(name);
                return v == "1" || strcasecmp(v.c_str(), "true") == 0;
            };
            const std::string bitmapName = fieldText("bitmap");
            if (!bitmapName.empty()) {
                Texture* bar = GuiShared::bitmap(bitmapName);
                if (bar && bar->loaded)
                    drawTexRegion(r, bar, 0, 0, (float)bar->width, (float)bar->height,
                                  x, y, ctl->extentX, ctl->extentY);
            }
            ColorF fillColor{0, 0, 0, 0};
            const std::string fillText = fieldText("fillColor");
            if (!fillText.empty())
                sscanf(fillText.c_str(), "%f %f %f %f", &fillColor.r, &fillColor.g, &fillColor.b, &fillColor.a);
            const std::string opacityText = fieldText("opacity");
            if (!opacityText.empty()) fillColor.a *= (float)atof(opacityText.c_str());
            int rx = 0, ry = 0, rw = (int)ctl->extentX, rh = (int)ctl->extentY;
            const std::string region = fieldText("subRegion");
            if (!region.empty()) sscanf(region.c_str(), "%d %d %d %d", &rx, &ry, &rw, &rh);
            float fill = ctl->hudValueSet ? ctl->hudValue : 0.0f;
            auto& game = Engine::instance().game();
            const bool recordedStream = game.isDemoPlaying() || game.isLiveClient();
            const bool remote = game.isConnected() || recordedStream;
            if (remote) {
                // These fills track a subject, unlike the generic scripted bar.
                // Don't feed last frame's value back after the Camera releases it.
                if (cn != "HudBarBaseCtrl") fill = 0.0f;
                auto ghostAt = [&](int index) -> const GhostEntry* {
                    if (index < 0) return nullptr;
                    if (recordedStream) {
                        const auto* parser = game.getDemoParser();
                        return parser ? parser->getGhostTracker().getGhost(index) : nullptr;
                    }
                    return game.getLiveGhost(index);
                };
                int index = s_monitorHudSubject >= 0 ? s_monitorHudSubject : game.getControlGhostIndex();
                const GhostEntry* ghost = ghostAt(index);
                const bool fromCamera = !ghost || ghost->className == "Camera";
                // An observer Camera follows the actual orbit subject.
                const int orbit = fromCamera ? game.getObservedGhostIndex() : -1;
                if (orbit >= 0) {
                    index = orbit;
                    ghost = ghostAt(index);
                }
                if (ghost && cn != "HudHeat" && fieldTrue("displayMounted") && ghost->mountObject >= 0) {
                    index = ghost->mountObject;
                    ghost = ghostAt(index);
                }
                if (ghost && ghost->className != "Camera") {
                    if (cn == "HudDamage") {
                        fill = HudParity::resourceFraction(ghost->health, ghost->maxHealth);
                    } else if (cn == "HudEnergy") {
                        fill = HudParity::resourceFraction(ghost->energy);
                    } else if (cn == "HudCapacitor") {
                        // A turret's capacitor; anything else its energy, as
                        // Torch's own player shows.
                        fill = ghost->capacitor >= 0.0f ? ghost->capacitor
                                                        : HudParity::resourceFraction(ghost->energy);
                    } else if (cn == "HudHeat") {
                        const bool isPlayer = ObserverParity::isPlayerClass(ghost->className);
                        const bool isVehicle = ObserverParity::isVehicleClass(ghost->className);
                        if (fromCamera && !isPlayer) {
                            fill = HudParity::cameraThermalFill(false, isVehicle, 0.0f);
                        } else if (!recordedStream && isPlayer) {
                            fill = !fromCamera ? game.player().heat() / 100.0f : ghost->liveHeat;
                        } else {
                            // Direct/demo-stream prediction has its own time base.
                            // Preserve its current estimate until it is integrated at replay ticks.
                            struct HeatTrack { float heat = 0.0f; double time = -1.0; };
                            static std::unordered_map<int, HeatTrack> heatTracks;
                            const double now = Engine::instance().timer().now();
                            HeatTrack& track = heatTracks[index];
                            const bool jetting = ghost->jetting || ghost->vehicleJetting ||
                                (index == game.getControlGhostIndex() && ghost->prediction.jetting);
                            if (track.time >= 0.0 && now >= track.time)
                                track.heat = EyeCandy::stepHeat(track.heat, jetting,
                                                                (float)std::min(now - track.time, 0.25));
                            track.time = now;
                            fill = track.heat;
                            if (heatTracks.size() > 512) heatTracks.clear();
                        }
                    }
                }
            } else if (!remote && game.state() == Game::Playing) {
                if (cn == "HudDamage")
                    fill = HudParity::resourceFraction(game.player().health(), game.player().maxHealth());
                else if (cn == "HudEnergy" || cn == "HudCapacitor")
                    fill = HudParity::resourceFraction(game.player().energy(), game.player().maxEnergy());
                else if (cn == "HudHeat")
                    fill = game.player().heat() / 100.0f;
            }
            if (fill > 1.0f) fill /= 100.0f;
            fill = std::clamp(fill, 0.0f, 1.0f);
            // The t2launch hook (l33thax on Windows) keeps the fill a bar draws
            // in its value field, so a scripted HUD reads it with getValue()
            // or .value; inverted bars still store the real value.
            ctl->hudValue = fill;
            ctl->hudValueSet = true;
            char valueText[32];
            snprintf(valueText, sizeof(valueText), "%g", fill);
            if (HookOptions::instance().getBool("ui.hud_get_value")) {
                ctl->fields["value"] = valueText;
                if (auto* object = ctl->scriptObject()) object->fields["value"] = VMValue(valueText);
            }
            // The fill is laid out in the subRegion and clipped to the extent.
            const EyeCandy::BarRect bar = EyeCandy::barFillRect(
                (int32_t)x + rx, (int32_t)y + ry, rw, rh, fill,
                HookOptions::instance().getBool("ui.vertical_fill") && fieldTrue("verticalFill"),
                HookOptions::instance().getBool("ui.bar_flip") && fieldTrue("flipVertical"),
                HookOptions::instance().getBool("ui.bar_flip") && fieldTrue("flipHorizontal"));
            const float left = std::max((float)bar.x, x), top = std::max((float)bar.y, y);
            const float right = std::min((float)(bar.x + bar.width), x + ctl->extentX);
            const float bottom = std::min((float)(bar.y + bar.height), y + ctl->extentY);
            if (fillColor.a > 0.0f && right > left && bottom > top)
                r.drawRectFill({left, top, 0}, {right, bottom, 0}, fillColor);
        } else if (cn == "HudCompass") {
            // Compass: rotate cardinal labels with the active camera heading.
            float cx = x + ctl->extentX * 0.5f, cy = y + ctl->extentY * 0.5f;
            float radius = std::min(ctl->extentX, ctl->extentY) * 0.4f;
            // The stock control sets textColor (green) and uses clockProfile's
            // font; every cardinal letter reads in that one colour.
            ColorF compassColor{0.0f, 1.0f, 0.0f, 1.0f};
            const std::string compassTextColor = GuiShared::field(*ctl, "textColor");
            if (!compassTextColor.empty()) parseColor(compassTextColor, compassColor);
            compassColor.a *= std::clamp((float)std::atof(GuiShared::field(*ctl, "opacity", "1").c_str()), 0.0f, 1.0f);
            if (Font* compassFont = getProfileFont(getProfile(ctl->profileName))) hf = compassFont;
            if (hf) {
                const float heading = std::atan2(r.cameraTarget.x - r.cameraPos.x,
                                                 -(r.cameraTarget.z - r.cameraPos.z));
                const char* labels[] = {"N", "E", "S", "W"};
                const bool observerFace = ctl->name == "compass" && liveObserverHud(Engine::instance());
                constexpr float quarterTurn = 3.14159265359f * 0.5f;
                if (observerFace) {
                    const float outer = std::min(ctl->extentX, ctl->extentY) * 0.5f;
                    const float inner = std::max(0.0f, outer - 5.0f);
                    for (int i = 0; i < 4; ++i) {
                        const float diagonal = (i + 0.5f) * quarterTurn - heading;
                        const float dx = std::sin(diagonal), dy = -std::cos(diagonal);
                        r.drawLine({cx + dx * inner, cy + dy * inner, 0},
                                   {cx + dx * outer, cy + dy * outer, 0}, compassColor);
                    }
                }
                const MatrixF hudView = r.view;
                for (int i = 0; i < 4; ++i) {
                    const float bearing = i * quarterTurn - heading;
                    const float px = cx + std::sin(bearing) * radius;
                    const float py = cy - std::cos(bearing) * radius;
                    const Point2F lw = hf->measure(labels[i], 1.0f);
                    if (observerFace) {
                        // The letters turn with the compass ring, not merely
                        // its label positions (east and west are sideways).
                        MatrixF glyphView;
                        glyphView.setRotationZ(bearing);
                        glyphView.setTranslation({px, py, 0});
                        r.setView(hudView * glyphView);
                        hf->render(labels[i], -lw.x * 0.5f, -lw.y * 0.5f, compassColor, 1.0f);
                        r.setView(hudView);
                    } else {
                        hf->render(labels[i], px - lw.x * 0.5f, py - lw.y * 0.5f, compassColor, 1.0f);
                    }
                }
            }
        } else if (cn == "HudClock") {
            // Stock shows the time over the compass in both player and
            // observer views, without the old plate named by PlayGui.
            // A different bitmap on an authored clock still draws normally.
            const std::string bitmapName = GuiShared::field(*ctl, "bitmap", ctl->bitmap);
            const bool unusedStockPlate = strcasecmp(ctl->name.c_str(), "clockHud") == 0 &&
                                          bitmapName == "gui/hud_mistimer";
            if (!bitmapName.empty() && !unusedStockPlate)
                if (Texture* tex = GuiShared::bitmap(bitmapName); tex && tex->loaded)
                    drawTexRegion(r, tex, 0, 0, (float)tex->width, (float)tex->height,
                                  x, y, ctl->extentX, ctl->extentY);
            auto* clockProfile = getProfile(ctl->profileName);
            Font* clockFont = getProfileFont(clockProfile);
            if (clockFont) {
                const auto end = ctl->fields.find("clockAnchorSeconds");
                double now = SimState::simTime();
                double anchor = end == ctl->fields.end() ? 0 : std::atof(end->second.c_str());
                auto& engine = Engine::instance();
                if (strcasecmp(ctl->name.c_str(), "clockHud") == 0 && engine.hasGame()) {
                    const auto& game = engine.game();
                    if (game.isDemoPlaying() && !game.isLiveClient())
                        if (const auto* parser = game.getDemoParser())
                            if (const auto recorded = parser->clockAnchor()) {
                                now = game.getDemoTime();
                                anchor = *recorded;
                            }
                }
                const int secondsLeft = HudClock::displaySeconds(now, anchor);
                char timeText[32];
                snprintf(timeText, sizeof(timeText), "%02d:%02d", secondsLeft / 60, secondsLeft % 60);
                float rx = 0, ry = 0, rw = ctl->extentX, rh = ctl->extentY;
                const std::string region = GuiShared::field(*ctl, "subRegion");
                if (!region.empty()) sscanf(region.c_str(), "%f %f %f %f", &rx, &ry, &rw, &rh);
                ColorF colors[10];
                profileFontColors(clockProfile, colors);
                const float tw = clockFont->measure(timeText).x;
                drawTextN(clockFont, timeText, x + rx + std::floor((rw - tw) / 2.0f),
                          y + ry + std::floor((rh - (float)clockFont->charHeight) / 2.0f), colors);
            }
        } else if (cn == "HudZoom") {
            // hud.cs resizes ZoomHud to the region a zoom step will magnify
            // and shows it for a few seconds; the profile supplies the
            // translucent fill and the border.
            ColorF fill{0.0f, 64.0f / 255.0f, 100.0f / 255.0f, 80.0f / 255.0f};
            ColorF border{40.0f / 255.0f, 205.0f / 255.0f, 170.0f / 255.0f, 1.0f};
            bool drawBorder = true;
            if (prof) {
                auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), fill);
                auto bi = prof->fields.find("borderColor"); if (bi != prof->fields.end()) parseColor(bi->second.toString(), border);
                auto bo = prof->fields.find("border");
                if (bo != prof->fields.end()) { const std::string v = bo->second.toString(); drawBorder = v == "true" || v == "1"; }
            }
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, fill);
            if (drawBorder) {
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + 1, 0}, border);
                r.drawRectFill({x, y + ctl->extentY - 1, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, border);
                r.drawRectFill({x, y, 0}, {x + 1, y + ctl->extentY, 0}, border);
                r.drawRectFill({x + ctl->extentX - 1, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, border);
            }
        } else if (cn == "HudPulsingBitmap" || cn == "HudBitmapCtrl" ||
                   cn == "HudCrosshair") {
            Texture* tex = nullptr;
            if (!ctl->bitmap.empty() && !hideObserverBitmap(ctl->bitmap)) tex = t2Bitmap(r, ctl->bitmap);
            ColorF tint{1, 1, 1, 1};
            auto colorIt = ctl->fields.find("color");
            if (colorIt != ctl->fields.end()) parseColor(colorIt->second, tint);
            if (cn == "HudPulsingBitmap") {
                // Retail: alpha = opacity * triangle wave over pulseRate ms
                // ((ms % rate) / (rate / 2), folded at 1), only when both
                // pulse and pulseRate are non-zero.
                const std::string opacityText = GuiShared::field(*ctl, "opacity", "1");
                float alpha = std::clamp((float)std::atof(opacityText.c_str()), 0.0f, 1.0f);
                const std::string pulseText = GuiShared::field(*ctl, "pulse");
                const int rate = std::atoi(GuiShared::field(*ctl, "pulseRate", "1000").c_str());
                if ((pulseText == "1" || pulseText == "true") && rate > 0) {
                    const int ms = (int)(Engine::instance().timer().now() * 1000.0);
                    const int half = std::max(1, rate / 2);
                    float t = (float)(ms % rate) / (float)half;
                    if (t >= 1.0f) t = 2.0f - t;
                    alpha *= t;
                }
                tint.a *= alpha;
            }
            if (tex && tex->loaded) {
                float drawX = x, drawY = y;
                float drawW = ctl->extentX, drawH = ctl->extentY;
                const auto enabled = [&](const char* field) {
                    const std::string value = GuiShared::field(*ctl, field);
                    return value == "1" || value == "true";
                };
                if (enabled("autoResize")) {
                    drawW = (float)tex->width;
                    drawH = (float)tex->height;
                }
                if (enabled("autoCenter") && ctl->parent) {
                    float parentX = 0, parentY = 0;
                    GuiShared::canvasPosition(*ctl->parent, parentX, parentY);
                    drawX = parentX + (ctl->parent->extentX - drawW) * 0.5f;
                    drawY = parentY + (ctl->parent->extentY - drawH) * 0.5f;
                }
                float u0 = enabled("flipHorizontal") ? 1.0f : 0.0f;
                float u1 = 1.0f - u0;
                float v0 = enabled("flipVertical") ? 1.0f : 0.0f;
                float v1 = 1.0f - v0;
                r.drawTexturedRectUV({drawX, drawY, 0}, {drawX + drawW, drawY + drawH, 0}, tex->id,
                                     u0, v0, u1, v1, &tint);
            } else if (ctl->text.empty() && ctl->bitmap.empty()) {
                // Bitmap HUD: semi-transparent background, no fill to let 3D show through
                // Draw a subtle outline so the control area is visible
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + 1, 0}, {0.5f,0.5f,0.6f,0.2f});
                r.drawRectFill({x, y + ctl->extentY - 1, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.5f,0.5f,0.6f,0.2f});
            }
        } else if (cn == "HudNetDisplay") {
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0},
                           {0.02f, 0.04f, 0.05f, 0.65f});
            if (hf) {
                int ping = 0;
                uint64_t received = 0, sent = 0;
                float packetLoss = -1.0f;
                if (auto* conn = Engine::instance().game().activeConnection())
                    ping = (int)conn->ping(), received = conn->receivedPacketCount(), sent = conn->sentPacketCount();
                else if (Engine::instance().game().isDemoPlaying()) {
                    if (auto* parser = Engine::instance().game().getDemoParser()) {
                        ping = std::max(0, (int)std::lround(parser->getRoundTripTime() * 1000.0f));
                        received = parser->getPacketsParsed();
                        const auto& players = parser->getPlayerInfo();
                        if (!players.empty()) {
                            int lossTotal = 0;
                            for (const auto& player : players) lossTotal += player.packetLoss;
                            packetLoss = (float)lossTotal / (float)players.size();
                        }
                    }
                }
                char netText[96];
                if (packetLoss >= 0.0f)
                    snprintf(netText, sizeof(netText), "%dms L:%.0f%% RX:%llu TX:%llu", ping,
                             packetLoss, (unsigned long long)received, (unsigned long long)sent);
                else
                    snprintf(netText, sizeof(netText), "%dms  RX:%llu TX:%llu", ping,
                             (unsigned long long)received, (unsigned long long)sent);
                hf->render(netText, x + 5, y + 4, {0.4f, 1.0f, 0.4f, 0.9f}, 0.75f);
                hf->render("NET", x + 5, y + ctl->extentY - 15,
                           {0.7f, 0.8f, 0.8f, 0.8f}, 0.8f);
            }
            auto graphIt = ctl->fields.find("renderGraph");
            if (graphIt != ctl->fields.end() && (graphIt->second == "1" || graphIt->second == "true")) {
                const double now = Engine::instance().timer().now();
                auto* conn = Engine::instance().game().activeConnection();
                const bool demo = Engine::instance().game().isDemoPlaying();
                if ((conn || demo) && (ctl->netLastSample <= 0.0 || now - ctl->netLastSample >= 0.05)) {
                    const uint64_t currentReceived = conn
                        ? conn->receivedPacketCount()
                        : (Engine::instance().game().getDemoParser()
                            ? Engine::instance().game().getDemoParser()->getPacketsParsed() : 0);
                    const uint64_t currentSent = conn ? conn->sentPacketCount() : 0;
                    const uint64_t packets = (currentReceived >= ctl->netLastReceived
                                                  ? currentReceived - ctl->netLastReceived : 0) +
                                             (currentSent >= ctl->netLastSent
                                                  ? currentSent - ctl->netLastSent : 0);
                    ctl->netHistory.push_back((float)std::min<uint64_t>(packets, 64));
                    ctl->netLastReceived = currentReceived;
                    ctl->netLastSent = currentSent;
                    ctl->netLastSample = now;
                    const size_t limit = 100;
                    if (ctl->netHistory.size() > limit)
                        ctl->netHistory.erase(ctl->netHistory.begin(),
                                              ctl->netHistory.begin() + (ctl->netHistory.size() - limit));
                }
                if (ctl->netHistory.size() > 1) {
                    const float maxValue = 64.0f;
                    for (size_t i = 1; i < ctl->netHistory.size(); ++i) {
                        const float x0 = x + ctl->extentX * (float)(i - 1) /
                                         (float)(ctl->netHistory.size() - 1);
                        const float x1 = x + ctl->extentX * (float)i /
                                         (float)(ctl->netHistory.size() - 1);
                        const float y0 = y + ctl->extentY -
                            ctl->extentY * ctl->netHistory[i - 1] / maxValue;
                        const float y1 = y + ctl->extentY -
                            ctl->extentY * ctl->netHistory[i] / maxValue;
                        r.drawLine({x0, y0, 0}, {x1, y1, 0}, {0.1f, 0.9f, 0.6f, 0.8f});
                    }
                }
            }
        } else if (cn == "HudWeapons" || cn == "HudVehicleWeapon" || cn == "HudInventory") {
            const bool inventory = cn == "HudInventory";
            // HUD bitmap names are relative to textures/ ("gui/hud_disc").
            auto hudTexture = [&](const std::string& name) -> Texture* { return t2Bitmap(r, name); };
            auto loadHudBitmap = [&](const char* field) -> Texture* {
                auto it = ctl->fields.find(field);
                return it == ctl->fields.end() ? nullptr : hudTexture(it->second);
            };
            Texture* background = loadHudBitmap("backgroundBitmap");
            Texture* highlight = loadHudBitmap("highlightBitmap");
            Texture* infiniteAmmo = loadHudBitmap("infiniteAmmoBitmap");
            // The bitmap dimensions and GUI offsets define stock weapon rows
            // and inventory columns, not the enclosing control's extent.
            const bool bitmapSlots = (inventory || cn == "HudWeapons") && background;
            auto offset = [&](const char* key, Point2F fallback) {
                const std::string value = GuiShared::field(*ctl, key);
                Point2F result{};
                return std::sscanf(value.c_str(), "%f %f", &result.x, &result.y) == 2 &&
                    std::isfinite(result.x) && std::isfinite(result.y) ? result : fallback;
            };
            const Point2F panelOfs = bitmapSlots ? offset("backGroundOffset", {0, 0}) : Point2F{};
            const Point2F highlightOfs = bitmapSlots ? offset("highLightOffset", {0, 0}) : Point2F{};
            const Point2F iconOfs = bitmapSlots ? offset("iconOffset", {1, 1}) : Point2F{};
            const Point2F ammoOfs = bitmapSlots ? offset("ammoOffset", {6, 24}) : Point2F{};
            const float slotStep = bitmapSlots ? std::max(1.0f,
                (float)(inventory ? background->width : background->height) +
                (float)std::atoi(GuiShared::field(*ctl, "backGroundSpace", "2").c_str())) : 0.0f;
            auto drawNative = [&](Texture* bitmap, float tx, float ty) {
                if (bitmap)
                    r.drawTexturedRect({tx, ty, 0},
                       {tx + bitmap->width, ty + bitmap->height, 0}, bitmap->id);
            };
            if (!ctl->hudSlots.empty()) {
                // Carried items stack in slot order without gaps.
                int shown = 0;
                for (size_t i = 0; i < ctl->hudSlots.size(); ++i) {
                    const auto& slot = ctl->hudSlots[i];
                    if (!slot.visible) continue;
                    const int row = shown++;
                    if (bitmapSlots) {
                        const float sx = x + (inventory ? row * slotStep : 0.0f);
                        const float sy = y + (inventory ? 0.0f : row * slotStep);
                        drawNative(background, sx + panelOfs.x, sy + panelOfs.y);
                        if (slot.active) drawNative(highlight, sx + highlightOfs.x, sy + highlightOfs.y);
                        drawNative(hudTexture(slot.bitmap), sx + iconOfs.x, sy + iconOfs.y);
                        if (slot.amount < 0) {
                            drawNative(infiniteAmmo, sx + ammoOfs.x, sy + ammoOfs.y);
                        } else if (hf) {
                            hf->render(std::to_string(slot.amount).c_str(), sx + ammoOfs.x,
                                sy + ammoOfs.y, {0.8f, 1.0f, 1.0f, 1.0f}, 1.0f);
                        }
                        continue;
                    }
                    const float sx = x + (inventory ? (float)row * 30.0f : 2.0f);
                    const float sy = y + (inventory ? 2.0f : (float)row * 30.0f);
                    const float sw = inventory ? 28.0f : ctl->extentX - 4.0f;
                    const float sh = inventory ? ctl->extentY - 4.0f : 28.0f;
                    if (background)
                        r.drawTexturedRect({sx, sy, 0}, {sx + sw, sy + sh, 0}, background->id);
                    if (slot.active && highlight)
                        r.drawTexturedRect({sx, sy, 0}, {sx + sw, sy + sh, 0}, highlight->id);
                    else if (slot.active)
                        r.drawRectFill({sx, sy, 0}, {sx + sw, sy + sh, 0},
                                       {0.3f, 0.7f, 0.8f, 0.45f});
                    Texture* tex = hudTexture(slot.bitmap);
                    if (tex)
                        r.drawTexturedRect({sx + 2, sy + 2, 0}, {sx + sw - 2, sy + sh - 2, 0}, tex->id);
                    // Infinite ammo shows its bitmap where the count would be.
                    if (slot.amount < 0 && infiniteAmmo) {
                        const float iw = (float)infiniteAmmo->width, ih = (float)infiniteAmmo->height;
                        r.drawTexturedRect({sx + 3, sy + sh - 3 - ih, 0}, {sx + 3 + iw, sy + sh - 3, 0},
                                           infiniteAmmo->id);
                    }
                    if (hf && slot.amount >= 0)
                        hf->render(std::to_string(slot.amount).c_str(), sx + 3, sy + sh - 13,
                                   {1.0f, 1.0f, 0.6f, 0.95f}, 0.8f);
                }
            }
            const int weapon = Engine::instance().game().player().currentWeapon();
            if (ctl->hudSlots.empty() && hf && weapon >= 0 && weapon < Engine::instance().game().player().weaponCount()) {
                const auto& item = Engine::instance().game().player().weapon(weapon);
                const char* name = (item.type >= 0 && item.type < gWeaponCount)
                    ? gWeaponTable[item.type].name : "Weapon";
                hf->render(name, x + 3, y + 2, {0.7f, 1.0f, 0.8f, 0.9f}, 0.8f);
                hf->render(std::to_string(item.ammo).c_str(), x + 3, y + ctl->extentY - 14,
                           {1.0f, 1.0f, 0.6f, 0.9f}, 0.9f);
            }
        } else if (cn == "HudScoreCtrl") {
            // The objective HUD uses the profile's three-part glass window.
            // Preserve the native edges and stretch only the center.
            const float opacity = std::clamp((float)std::atof(
                GuiShared::field(*ctl, "opacity", "1").c_str()), 0.0f, 1.0f);
            ColorF border{30.0f / 255.0f, 59.0f / 255.0f, 56.0f / 255.0f, 1.0f};
            if (prof) {
                const auto color = prof->fields.find("borderColor");
                if (color != prof->fields.end()) parseColor(color->second.toString(), border);
                const auto bitmap = prof->fields.find("bitmap");
                Texture* tex = bitmap != prof->fields.end() ? t2Bitmap(r, bitmap->second.toString()) : nullptr;
                if (const auto* cells = textureBitmapArray(tex); cells && cells->size() == 3) {
                    const auto& left = (*cells)[0];
                    const auto& right = (*cells)[2];
                    const float lw = std::min((float)left.w, ctl->extentX * 0.5f);
                    const float rw = std::min((float)right.w, ctl->extentX - lw);
                    const ColorF tint{1.0f, 1.0f, 1.0f, opacity};
                    const auto draw = [&](const T2Cell& cell, float offset, float width) {
                        drawTexRegion(r, tex, (float)cell.x, (float)cell.y, (float)cell.w, (float)cell.h,
                                      x + offset, y, width, ctl->extentY, &tint);
                    };
                    draw(left, 0.0f, lw);
                    draw((*cells)[1], lw, ctl->extentX - lw - rw);
                    draw(right, ctl->extentX - rw, rw);
                }
            }
            border.a *= opacity;
            const ColorF shadow{border.r * 0.75f, border.g * 0.75f, border.b * 0.75f, border.a};
            float top = 0.0f, bottom = 0.0f, left = 0.0f, right = 0.0f;
            sscanf(GuiShared::field(*ctl, "verticalInset").c_str(), "%f %f", &top, &bottom);
            sscanf(GuiShared::field(*ctl, "horizontalInset").c_str(), "%f %f", &left, &right);
            auto separatorIt = ctl->fields.find("separators");
            if (separatorIt != ctl->fields.end() && top + bottom < ctl->extentY) {
                std::string value;
                for (char c : separatorIt->second + " ") {
                    if (c == ' ' || c == '\t') {
                        if (!value.empty()) {
                            const float sepX = (float)std::atof(value.c_str());
                            if (sepX >= 1.0f && sepX + 1.0f <= ctl->extentX) {
                                r.drawRectFill({x + sepX - 1, y + top, 0},
                                               {x + sepX, y + ctl->extentY - bottom, 0}, border);
                                r.drawRectFill({x + sepX, y + top, 0},
                                               {x + sepX + 1, y + ctl->extentY - bottom, 0}, shadow);
                            }
                            value.clear();
                        }
                    } else value += c;
                }
            }
            auto horizontalIt = ctl->fields.find("horzSeparator");
            if (horizontalIt != ctl->fields.end() && horizontalIt->second == "1" &&
                left + right < ctl->extentX && ctl->extentY >= 4.0f) {
                const float lineY = y + std::round(ctl->extentY * 0.5f);
                r.drawRectFill({x + left, lineY, 0}, {x + ctl->extentX - right, lineY + 1, 0}, border);
                r.drawRectFill({x + left, lineY + 1, 0}, {x + ctl->extentX - right, lineY + 2, 0}, shadow);
            }
        } else if (cn == "HudNavDisplay") {
            // GuiHudNavProfile names no font, so the markers' text takes the engine default profile's:
            // the fixed-width Lucida Console.
            if (!(prof && prof->fields.count("fontType")))
                if (Font* mono = r.getFont("Lucida Console", 12)) hf = mono;
            // Project live/demo player ghosts into the HUD's 2D viewport. The
            // stock script owns marker visibility and labels; this renderer
            // supplies the world-space friend/foe indicator and health bar.
            const auto& cameraPos = r.cameraPos;
            Point3F forward{r.cameraTarget.x - cameraPos.x,
                            r.cameraTarget.y - cameraPos.y,
                            r.cameraTarget.z - cameraPos.z};
            const float forwardLen = std::sqrt(forward.x * forward.x +
                                               forward.y * forward.y +
                                               forward.z * forward.z);
            if (forwardLen > 0.001f) {
                forward.x /= forwardLen; forward.y /= forwardLen; forward.z /= forwardLen;
                Point3F up{0, 1, 0};
                Point3F right{forward.z, 0, -forward.x};
                const float rightLen = std::sqrt(right.x * right.x + right.z * right.z);
                if (rightLen > 0.001f) {
                    right.x /= rightLen; right.z /= rightLen;
                    up = {right.z * forward.y, right.x * 0.0f - right.x * forward.z,
                          -right.x * forward.y};
                    const float upLen = std::sqrt(up.x * up.x + up.y * up.y + up.z * up.z);
                    if (upLen > 0.001f) {
                        up.x /= upLen; up.y /= upLen; up.z /= upLen;
                    }
                }
                // PlayGui's markerImageNames[0..4], indexed by NavMarkerType:
                // triangle (mission waypoint), square (potential task),
                // diamond (assigned task), cross (client waypoint), circle (target).
                auto navMarkerImage = [](int type) {
                    static const char* const kImages[GuiControl::NumNavMarkerTypes] = {
                        "textures/small_triangle.png", "textures/small_square.png",
                        "textures/small_diamond.png", "textures/small_cross.png",
                        "textures/small_circle.png"};
                    return kImages[type];
                };
                auto isNavMarker = [](const GhostEntry* ghost) {
                    if (!ghost) return false;
                    if (ghost->className == "WayPoint")
                        return ghost->hasPosition && !ghost->waypoint.hidden;
                    const std::string& className = ghost->className;
                    // Vehicle classes end in "Vehicle"; VehicleBlocker is not one.
                    // Mission markers have no target, but a flag Item is marked
                    // by TargetInfo and does not have "Flag" in its ghost class.
                    return HudParity::navHudMarkerEligible(
                        ghost->isFlag,
                        className.find("Player") != std::string::npos,
                        ObserverParity::isVehicleClass(className),
                         className.find("Beacon") != std::string::npos,
                         className.find("Flag") != std::string::npos) ||
                        HudParity::navHudAssetAcquirable(className, ghost->targetId,
                                                       ghost->hasPosition, ghost->damageState);
                };
                auto ghostMarkerVisible = [ctl](const GhostEntry* ghost) {
                    if (!ghost) return false;
                    const bool missionWaypoint=ghost->className=="WayPoint"||ghost->isFlag||
                        ghost->className.find("Flag")!=std::string::npos;
                    return ctl->navMarkerVisible[missionWaypoint?GuiControl::NavMissionWaypoint:
                                                               GuiControl::NavTarget];
                };
                 struct TargetMark { float x = 0, y = 0, anchorX = 0, anchorY = 0, half = 8, screenDist = 1e9f, health = 1;
                                     ColorF color; Texture* tex = nullptr; std::string name; };
                 std::vector<TargetMark> targetMarks;
                 // HudNavDisplay's own fields (the stock navHud sets these).
                 auto navFloat = [&](const char* key, float fallback) {
                     auto f = ctl->fields.find(key);
                     return f != ctl->fields.end() ? (float)std::atof(f->second.c_str()) : fallback;
                 };
                 const float playerEyeZOffset = navFloat("playerEyeZOffset", 0.4f);
                 const float imageOffset = navFloat("imageOffset", 2.0f);
                 const bool renderXYProjection = VMValue(GuiShared::field(*ctl, "renderXYProjection", "0")).toBool();
                 const bool renderEdges = VMValue(GuiShared::field(*ctl, "renderEdgeMarkers", "1")).toBool();
                 const bool renderText = VMValue(GuiShared::field(*ctl, "renderMarkerText", "1")).toBool();
                 const Point2F extent{(float)ctl->extentX, (float)ctl->extentY};
                 auto projectMarker = [&](Point3F world, float margin, bool allowRear,
                                          bool allowEdge, bool rayToRim) {
                     if (!r.hasSceneCamera) return std::optional<HudNavProjection::MarkerPoint>{};
                     // Stock PlayGui reprojects an offscreen direction before
                     // clamping; custom HUDs retain their previous placement.
                     return HudNavProjection::projectMarker(r.sceneViewProjection.m, world,
                         cameraPos, forward, extent, margin, allowRear,
                         renderEdges && allowEdge, renderXYProjection,
                         rayToRim && ctl->name != "navHud", ctl->name == "navHud");
                 };
                 auto insetMarkerLabel = [&](float labelX, float labelY, Point2F size,
                                             float markerY, float half) {
                     const float pad = std::clamp(navFloat("markerTextEdgeOffset", 2.0f), 0.0f, extent.x * 0.5f);
                     labelX = std::clamp(labelX, x + pad, x + std::max(pad, extent.x - size.x - pad));
                     if (labelY + size.y > y + extent.y)
                         labelY = markerY - half - size.y - 2.0f;
                     return Point2F{labelX, std::clamp(labelY, y, y + std::max(0.0f, extent.y - size.y))};
                 };
                 auto& game = Engine::instance().game();
                 // watchServer's native Connection is an observer camera;
                 // which Player the camera follows is not its control object.
                 // Local playback and regular live play use the demo/engine
                 // ghost tracker, where control can move between Camera and Player.
                 bool suppressPlayerIff = false;
                 if (game.isDemoPlaying() || game.isLiveClient()) {
                     if (const auto* parser = game.getDemoParser()) {
                         const auto* control = parser->getGhostTracker().getGhost(
                             s_monitorHudSubject >= 0 ? s_monitorHudSubject : game.getControlGhostIndex());
                         suppressPlayerIff = control && control->className == "Camera";
                     }
                 } else if (const auto* watcher = game.activeConnection()) {
                     suppressPlayerIff = watcher->isConnected();
                 }
                 // The player carrying a team's flag: its target has render bit 0x2
                 // (CTFGame's playerGotFlagTarget) and belongs to the other team.
                 auto carrierOfFlag = [&](int flagGroup) {
                     auto isCarrier = [&](const GhostEntry* g) {
                         return g && (g->targetRenderFlags & 0x2) &&
                                g->className.find("Player") != std::string::npos &&
                                g->sensorGroup > 0 && g->sensorGroup != flagGroup;
                     };
                     if (Engine::instance().game().isDemoPlaying()) {
                         if (auto* parser = Engine::instance().game().getDemoParser())
                             for (int i : parser->getGhostTracker().getAllIndices())
                                 if (isCarrier(parser->getGhostTracker().getGhost(i))) return i;
                     } else {
                         for (int i : Engine::instance().game().getLiveGhostIndices())
                             if (isCarrier(Engine::instance().game().getLiveGhost(i))) return i;
                     }
                     return -1;
                 };
                 // The ordinary stock camera has no passive ghost nameplates.
                 // Explicit tasks and waypoints are drawn separately below;
                 // custom nav displays and the playing HUD are unchanged.
                 const bool stockCamera = ctl->name == "navHud" && liveObserverHud(Engine::instance());
                 const bool stockReplayHud = ctl->name == "navHud" &&
                     game.isDemoPlaying() && !game.isLiveClient();
                 auto formatNavDistance = [&](char (&out)[24], float meters, bool objective) {
                     if (objective && stockReplayHud)
                         snprintf(out, sizeof(out), "%.1f", meters);
                     else
                         snprintf(out, sizeof(out), "%dm", (int)std::lround(meters));
                 };
                 auto targetFlagSlot = [&game](const GhostEntry& ghost) -> const V12::DecodedDataBlock::HudSlot* {
                     if (!ghost.hasDatablock) return nullptr;
                     const V12::DecodedDataBlock* block = nullptr;
                     if (game.isDemoPlaying()) {
                         if (const auto* parser = game.getDemoParser()) {
                             const auto& blocks = parser->getInitialBlock().dataBlocks;
                             auto it = blocks.find((uint32_t)ghost.datablockId);
                             if (it != blocks.end()) block = &it->second.decoded;
                         }
                     } else {
                         block = game.liveDatablock((uint32_t)ghost.datablockId);
                     }
                     return block && block->hudSlots[1].present ? &block->hudSlots[1] : nullptr;
                 };
                 auto drawMarker = [&](const GhostEntry* ghost, int ghostIndex) {
                     if (!ghost || stockCamera) return;
                     const bool authoredWaypoint = ghost->className == "WayPoint";
                    const bool assetTarget = !ghost->isFlag && HudParity::navHudAssetAcquirable(
                        ghost->className, ghost->targetId, ghost->hasPosition, ghost->damageState);
                       if (!authoredWaypoint && (Engine::instance().game().isLiveClient() ||
                            (!Engine::instance().game().isDemoPlaying() &&
                             Engine::instance().game().activeConnection())) && !ghost->isFlag &&
                           !(ghost->targetRenderFlags & 0x2)) {  // flag markers have no sensor range
                         // Only targets visible to the client's sensor group.
                         if (!Engine::instance().game().isClientTargetVisible(ghost->targetId)) return;
                     }
                    if (ghost->isFlag && (!ghost->hasPosition || carrierOfFlag(ghost->sensorGroup) >= 0)) return;
                    const auto* flagSlot = ghost->isFlag ? targetFlagSlot(*ghost) : nullptr;
                    const bool pinsToEdge = authoredWaypoint || (ghost->isFlag && (!flagSlot || flagSlot->always));
                    const bool insetLabel = authoredWaypoint || ghost->isFlag;
                    // The flag item is hidden while carried (CTFGame hides it and mounts
                    // a FlagImage on the player), so a carrier marks itself instead.
                    const Vec3& markerPos = (Engine::instance().game().isDemoPlaying() &&
                                             ghost->hasRendered) ? ghost->renderPos : ghost->position;
                    Point3F world = Math::torquePointToYUp({markerPos.x, markerPos.y, markerPos.z});
                    const bool playerMarker = ghost->className.find("Player") != std::string::npos;
                    if (playerMarker) {
                        // A player's marker stands playerEyeZOffset above its
                        // eye (over the head), not at its centre.
                        const auto& eyes = Engine::instance().game().demoEyePositions;
                        auto eye = eyes.find(ghostIndex);
                        if (eye != eyes.end()) world = eye->second;
                        else world.y += 1.8f;
                        world.y += playerEyeZOffset;
                    } else if (assetTarget) {
                        float center[3];
                        if (game.ghostBoxCenter(ghostIndex, center))
                            world = Math::torquePointToYUp({center[0], center[1], center[2]});
                    } else if (!authoredWaypoint && (!flagSlot || flagSlot->center)) {
                        world.y += 1.0f;
                    }
                    // In the ordinary recorded PlayGui only objective markers,
                    // not the accompanying player IFF triangles, pin to the rim.
                    const bool allowMarkerEdge = (!flagSlot || flagSlot->always) &&
                        !(stockReplayHud && playerMarker);
                    const auto projection = projectMarker(world, insetLabel ? 7.5f : 5.0f,
                        pinsToEdge, allowMarkerEdge, pinsToEdge);
                    const bool playerCarriesFlag = playerMarker && ghost->hasPosition &&
                        (ghost->targetRenderFlags & 0x2);
                    if (!projection && !playerCarriesFlag) return;
                     int listenerGroup = Engine::instance().game().player().team();
                     const auto* connection = Engine::instance().game().activeConnection();
                     if (connection)
                         listenerGroup = connection->observerSensorGroup();
                     else if (const auto* parser = Engine::instance().game().getDemoParser())
                         listenerGroup = parser->clientSensorGroup();
                     const int targetGroup = authoredWaypoint ? ghost->waypoint.team : ghost->sensorGroup;
                     // A file replay's local Player is not the recorder. For
                     // team IFF use the recorded viewer and target groups;
                     // leave live masks and unassigned targets as before.
                     // A live client never receives the server's friendly masks
                     // (they are script state on the server), so its
                     // Player.team() fallback would call every teammate an enemy.
                     // Same group is the friend test there until a mask exists.
                     const bool recordedTeamIFF = game.isDemoPlaying() &&
                         (!game.isLiveClient() || game.getTargetFriendlyMask(listenerGroup) == 0) &&
                         listenerGroup > 0 && targetGroup > 0;
                     const bool friendUnit = recordedTeamIFF ? listenerGroup == targetGroup :
                         game.isTargetFriendly(listenerGroup, targetGroup);
                    ColorF color = friendUnit ? ColorF{0.2f, 1.0f, 0.3f, 0.95f}
                                               : ColorF{1.0f, 0.2f, 0.2f, 0.95f};
                     const uint32_t targetMask = targetGroup >= 0 && targetGroup < 32
                         ? (uint32_t(1) << targetGroup) : 0;
                     if (Engine::instance().game().isDemoPlaying()) {
                         if (const auto* parser = Engine::instance().game().getDemoParser()) {
                             const auto it = parser->getSensorGroupColors().find(
                                 {listenerGroup, targetMask});
                             if (it != parser->getSensorGroupColors().end()) {
                                 const uint32_t packed = it->second;
                                 color = {(packed & 0xff) / 255.0f,
                                          ((packed >> 8) & 0xff) / 255.0f,
                                          ((packed >> 16) & 0xff) / 255.0f,
                                          ((packed >> 24) & 0xff) / 255.0f};
                             }
                         }
                     } else if (connection) {
                         if (auto packed = connection->observerSensorColor(listenerGroup, targetMask)) {
                             color = {(*packed & 0xff) / 255.0f,
                                      ((*packed >> 8) & 0xff) / 255.0f,
                                      ((*packed >> 16) & 0xff) / 255.0f,
                                      ((*packed >> 24) & 0xff) / 255.0f};
                         }
                     }
                    if (playerMarker && std::getenv("TORCH_NET_TRACE")) {
                        static std::map<int, std::string> lastTraced;
                        char line[200];
                        snprintf(line, sizeof(line), "viewer group %d, target group %d, friend=%d, color=%08x, live=%d",
                                 listenerGroup, targetGroup, (int)friendUnit,
                                 (unsigned)(color.r * 255.0f) | (unsigned)(color.g * 255.0f) << 8 | (unsigned)(color.b * 255.0f) << 16,
                                 connection ? 1 : 0);
                        auto& last = lastTraced[ghostIndex];
                        if (last != line) {
                            last = line;
                            Console::instance().printf(LogLevel::Info, "NavHud player %d: %s", ghostIndex, line);
                        }
                    }
                    // The *BeaconColor fields tint deployed beacons only; every
                    // other marker takes its sensor group's colour.
                     if (ghost->className.find("Beacon") != std::string::npos) {
                        auto colorIt = ctl->fields.find(friendUnit ? "friendBeaconColor" : "enemyBeaconColor");
                        if (colorIt != ctl->fields.end()) parseColor(colorIt->second, color);
                     }
                     color.a *= std::clamp(navFloat("opacity", 1.0f), 0.0f, 1.0f);
                    // Marker images scale from 1 down to minMarkerScale over
                    // markerScaleDistance; players use the allied/enemy triangle.
                    const float dx = world.x - cameraPos.x, dy = world.y - cameraPos.y,
                                dz = world.z - cameraPos.z;
                    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (assetTarget && !suppressPlayerIff && projection && !projection->edge &&
                        HudParity::targetAcquisitionWithinDistance(dist, game.world().visibleDistance)) {
                        const auto label = TargetNames::gameName(ghost->playerName, ghost->targetType);
                        if (!label.empty()) {
                            TargetMark asset;
                            asset.anchorX = x + projection->position.x;
                            asset.anchorY = y + projection->position.y;
                            asset.name = label;
                            asset.health = std::clamp(ghost->health / std::max(1.0f, ghost->maxHealth), 0.0f, 1.0f);
                            asset.color = color;
                            asset.screenDist = std::hypot(projection->raw.x - extent.x * .5f,
                                                          projection->raw.y - extent.y * .5f);
                            targetMarks.push_back(std::move(asset));
                        }
                    }
                    // A station/turret/sensor appears only when acquired; do
                    // not add a permanent waypoint above every base object.
                    if (assetTarget && !ObserverParity::isVehicleClass(ghost->className)) return;
                    float minScale = 0.5f, scaleDist = 1000.0f;
                    if (auto f = ctl->fields.find("minMarkerScale"); f != ctl->fields.end()) minScale = (float)std::atof(f->second.c_str());
                    if (auto f = ctl->fields.find("markerScaleDistance"); f != ctl->fields.end()) scaleDist = std::max(1.0f, (float)std::atof(f->second.c_str()));
                    const float markScale = 1.0f - (1.0f - minScale) * std::clamp(dist / scaleDist, 0.0f, 1.0f);
                    const bool isPlayer = ghost->className.find("Player") != std::string::npos;
                    const char* imagePath = isPlayer ? (friendUnit ? "textures/gui/hud_alliedtriangle.png"
                                                                    : "textures/gui/hud_enemytriangle.png")
                                          : ghost->isFlag ? "textures/commander/MiniIcons/com_flag_grey.png"
                                          : navMarkerImage(authoredWaypoint ? GuiControl::NavMissionWaypoint :
                                                                            GuiControl::NavTarget);
                    const std::string flagImage = flagSlot ?
                        (friendUnit ? flagSlot->friendlyImage : flagSlot->enemyImage) : std::string();
                    Texture* markTex = flagImage.empty() ? r.loadTexture(imagePath) :
                        r.loadTexture(("textures/" + flagImage + ".png").c_str());
                    auto objectiveTint = [&](const V12::DecodedDataBlock::HudSlot* slot) {
                        const float opacity = std::clamp(navFloat("opacity", 1.0f), 0.0f, 1.0f);
                        if (slot && !slot->modulated) return ColorF{1, 1, 1, opacity};
                        if (game.isDemoPlaying() && !game.isLiveClient()) {
                            if (const auto* parser = game.getDemoParser()) {
                                if (auto packed = parser->objectiveSensorGroupColor(listenerGroup, targetGroup)) {
                                    return ColorF{(*packed & 0xff) / 255.0f,
                                        ((*packed >> 8) & 0xff) / 255.0f,
                                        ((*packed >> 16) & 0xff) / 255.0f,
                                        ((*packed >> 24) & 0xff) / 255.0f * opacity};
                                }
                            }
                        }
                        return color;
                    };
                    if (ghost->isFlag) color = objectiveTint(flagSlot);
                    // Stock objective-slot icons keep their 16 px footprint
                    // even when a distant flag pins against the viewport edge.
                    const bool fixedObjectiveSize = ctl->name == "navHud";
                    const float half = (authoredWaypoint ? 10.0f : 8.0f) *
                        (ghost->isFlag && fixedObjectiveSize ? 1.0f : markScale);
                    auto drawImage = [&](float ix, float iy) {
                        if (markTex && markTex->loaded)
                            r.drawTexturedRectUV({ix - half, iy - half, 0}, {ix + half, iy + half, 0},
                                                 markTex->id, 0, 0, 1, 1, &color);
                        else
                            r.drawRectFill({ix - 3, iy - 3, 0}, {ix + 3, iy + 3, 0}, color);
                    };
                    if (isPlayer) {
                        // Objective markers are separate from the player IFF below.
                        // A flag carrier's target has render bit 0x2 (CTFGame's
                        // playerGotFlagTarget): the armor datablock's hud slot 1 says how
                        // it is drawn (com_flag_grey, always, centre of mass, distance).
                        // "Always" markers have no sensor range and clamp to the edge.
                        if (playerCarriesFlag) {
                            const auto* slot = targetFlagSlot(*ghost);
                            const std::string image = slot ? (friendUnit ? slot->friendlyImage : slot->enemyImage)
                                                           : "commander/MiniIcons/com_flag_grey";
                            const bool wantDistance = !slot || slot->distance;
                            const bool wantName = slot && slot->name;
                            const bool always = !slot || slot->always;
                            Point3F body = Math::torquePointToYUp({markerPos.x, markerPos.y, markerPos.z});
                            if (!slot || slot->center) {
                                float center[3];
                                bool usedCenter = false;
                                if (game.isDemoPlaying() && game.ghostBoxCenter(ghostIndex, center)) {
                                    const auto point = Math::torquePointToYUp({center[0], center[1], center[2]});
                                    // The query can return the raw ghost origin, or a model
                                    // centre left from its most recent visible frame.
                                    const float offset = std::hypot(point.x - body.x,
                                        point.y - body.y, point.z - body.z);
                                    if (point.y > body.y + 0.1f && offset < 4.0f) {
                                        body = point;
                                        usedCenter = true;
                                    }
                                }
                                if (!usedCenter) body.y += 1.0f;
                            }
                            if (const auto flag = projectMarker(body, 7.5f, always, always, always)) {
                                const float bx = x + flag->position.x, by = y + flag->position.y;
                                const float flagHalf = fixedObjectiveSize ? 8.0f : half;
                                const ColorF tint = objectiveTint(slot);
                                if (Texture* flagTex = r.loadTexture(("textures/" + image + ".png").c_str());
                                    flagTex && flagTex->loaded)
                                    r.drawTexturedRectUV({bx - flagHalf, by - flagHalf, 0}, {bx + flagHalf, by + flagHalf, 0},
                                                         flagTex->id, 0, 0, 1, 1, &tint);
                                ColorF flagCols[10];
                                profileFontColors(getProfile(ctl->profileName), flagCols);
                                ColorF flagText = flagCols[0];
                                if (flagText.r + flagText.g + flagText.b <= 0.0f) flagText = {1, 1, 1, 1};
                                if (renderText && hf) {
                                    if (wantDistance && !flag->edge) {
                                        char meters[24];
                                        const float distance = std::hypot(body.x - cameraPos.x,
                                            body.y - cameraPos.y, body.z - cameraPos.z);
                                        formatNavDistance(meters, distance, true);
                                        const Point2F mw = hf->measure(meters, 1.0f);
                                        hf->render(meters, bx - mw.x * 0.5f, by - flagHalf - mw.y - 1, flagText, 1.0f);
                                    }
                                    if (wantName && TargetNames::isShown(ghost->playerName)) {
                                        const Point2F lw = hf->measure(ghost->playerName.c_str(), 1.0f);
                                        const auto origin = insetMarkerLabel(bx - lw.x * 0.5f, by + flagHalf + 1, lw, by, flagHalf);
                                        hf->render(ghost->playerName.c_str(), origin.x, origin.y, flagText, 1.0f);
                                    }
                                }
                            }
                        }
                        // Stock camera mode omits the player triangle and
                        // reticle-acquired name/health overlay.
                        if (suppressPlayerIff || !projection) return;
                        const float mx = x + projection->raw.x, my = y + projection->raw.y;
                        const float markerX = x + projection->position.x;
                        const float markerY = y + projection->position.y;
                        // Players are drawn after the pass: the one under the
                        // reticle gets the name/health block, the rest an arrow.
                        const float ddx = mx - (x + ctl->extentX * 0.5f), ddy = my - (y + ctl->extentY * 0.5f);
                        TargetMark pm;
                        // The image sits imageOffset above the eye point.
                        pm.x = markerX; pm.y = markerY - imageOffset - half; pm.half = half; pm.color = color; pm.tex = markTex;
                        pm.anchorX = markerX; pm.anchorY = markerY;
                         pm.name = TargetNames::isShown(ghost->playerName) ? ghost->playerName : std::string();
                         pm.health = std::clamp(ghost->health / std::max(1.0f, ghost->maxHealth), 0.0f, 1.0f);
                         const bool inRange = HudParity::targetAcquisitionWithinDistance(
                             dist, Engine::instance().game().world().visibleDistance);
                         pm.screenDist = projection->edge || !inRange ? 1e9f : std::sqrt(ddx * ddx + ddy * ddy);
                        if (std::getenv("TORCH_NET_TRACE")) {
                            static std::map<int, std::string> lastAcquire;
                            char line[240];
                            snprintf(line, sizeof(line), "name='%s' targetId=%d dist=%.0f visibleDistance=%.0f inRange=%d edge=%d reticleDist=%.0f",
                                     ghost->playerName.c_str(), ghost->targetId, dist,
                                     Engine::instance().game().world().visibleDistance, (int)inRange,
                                     (int)projection->edge, std::min(pm.screenDist, 99999.0f));
                            auto& last = lastAcquire[ghostIndex];
                            if (last != line) {
                                last = line;
                                Console::instance().printf(LogLevel::Info, "NavHud acquire %d: %s", ghostIndex, line);
                            }
                        }
                        targetMarks.push_back(pm);
                        return;
                    }
                    const float markerX = x + projection->position.x;
                    const float markerY = y + projection->position.y;
                    drawImage(markerX, markerY);
                     // Target text only; shape and class names are not engine
                     // labels (a beacon read "BeaconObject").
                     // A beacon reads its type's name (setBeaconNames).
                     const std::string label = authoredWaypoint ? ghost->waypoint.name : ghost->isFlag ?
                         (TargetNames::gameName(ghost->playerName, ghost->targetType).empty() ? std::string("Flag") :
                          TargetNames::gameName(ghost->playerName, ghost->targetType)) :
                         ghost->className == "BeaconObject" ? beaconName(ghost->beaconType < 0 ? 0 : ghost->beaconType) :
                         (TargetNames::isShown(ghost->playerName) ? ghost->playerName :
                          TargetNames::isShown(ghost->targetType) ? ghost->targetType : std::string());
                    // Marker text takes the navHud profile's text colour, not the sensor group's.
                    ColorF markCols[10];
                    profileFontColors(getProfile(ctl->profileName), markCols);
                    ColorF markText = markCols[0];
                    if (markText.r + markText.g + markText.b <= 0.0f) markText = {1, 1, 1, 1};
                    if (renderText && hf) {
                        // Targets read their text centred below the image; flags
                        // and marker beacons (setBeaconNames type 1) also read
                        // their distance above it.
                        if ((ghost->isFlag && !projection->edge && (!flagSlot || flagSlot->distance)) ||
                            (ghost->className == "BeaconObject" && ghost->beaconType == 1)) {
                            char meters[24];
                            formatNavDistance(meters, dist, ghost->isFlag);
                            const Point2F mw = hf->measure(meters, 1.0f);
                            hf->render(meters, markerX - mw.x * 0.5f, markerY - half - mw.y - 1, markText, 1.0f);
                        }
                        if (!label.empty() && (!flagSlot || flagSlot->name)) {
                            const float labelScale = insetLabel ? 0.85f : 1.0f;
                            const Point2F lw = hf->measure(label.c_str(), labelScale);
                            float labelX = markerX - lw.x * 0.5f;
                            float labelY = markerY + half + 1.0f;
                            if (insetLabel) {
                                const auto origin = insetMarkerLabel(labelX, labelY + 3.0f,
                                                                     lw, markerY, half);
                                labelX = origin.x;
                                labelY = origin.y;
                                markText.a *= std::clamp(navFloat("opacity", 1.0f), 0.0f, 1.0f);
                            }
                            hf->render(label.c_str(), labelX, labelY, markText, labelScale);
                        }
                    }
                };
                // The kept potential task stays alive while it is in the
                // HUD target list; once it leaves the list it is dropped.
                if (!ctl->navKeptTarget.empty()) {
                    auto* kept = EngineObjects::get<ClientTargetObject>(ctl->navKeptTarget);
                    if (!kept || !HUDTargetList::keepAlive(kept)) ctl->navKeptTarget.clear();
                }
                // Sensor targets are Target markers.
                if (Engine::instance().game().isDemoPlaying()) {
                    if (auto* parser = Engine::instance().game().getDemoParser()) {
                        // The control object never marks itself.
                        const int control = s_monitorHudSubject >= 0 ? s_monitorHudSubject : game.getControlGhostIndex();
                        for (int index : parser->getGhostTracker().getAllIndices()) {
                            const auto* ghost = parser->getGhostTracker().getGhost(index);
                            if (ghost && index != control && isNavMarker(ghost)&&ghostMarkerVisible(ghost))
                                drawMarker(ghost, index);
                        }
                    }
                } else {
                    const int control = Engine::instance().game().getControlGhostIndex();
                    for (int index : Engine::instance().game().getLiveGhostIndices()) {
                        const auto* ghost = Engine::instance().game().getLiveGhost(index);
                        if (ghost && index != control && isNavMarker(ghost)&&ghostMarkerVisible(ghost))
                            drawMarker(ghost, index);
                    }
                }
                {
                    // The visible target nearest the reticle within acquireScreenRadius is
                    // "acquired": its name sits at the control's centre plus
                    // infoOffset with a damageRectSize health bar under it.
                    // Every player, acquired or not, keeps its allied/enemy arrow.
                    auto pair = [&](const char* key, float dx, float dy) {
                        auto f = ctl->fields.find(key);
                        if (f != ctl->fields.end()) std::sscanf(f->second.c_str(), "%f %f", &dx, &dy);
                        return Point2F{dx, dy};
                    };
                    const Point2F infoOff = pair("infoOffset", 24, 24);
                    const Point2F rectSize = pair("damageRectSize", 50, 12);
                    float radius = 75;
                    if (auto f = ctl->fields.find("acquireScreenRadius"); f != ctl->fields.end())
                        radius = (float)std::atof(f->second.c_str());
                    int best = -1;
                    for (size_t i = 0; i < targetMarks.size(); ++i)
                        if (targetMarks[i].screenDist <= radius &&
                            (best < 0 || targetMarks[i].screenDist < targetMarks[best].screenDist)) best = (int)i;
                    for (size_t i = 0; i < targetMarks.size(); ++i) {
                        const TargetMark& pm = targetMarks[i];
                        // The allied/enemy triangle art is already green/red.
                         if (pm.tex && pm.tex->loaded) {
                             const ColorF tint{1, 1, 1, pm.color.a};
                             r.drawTexturedRectUV({pm.x - pm.half, pm.y - pm.half, 0}, {pm.x + pm.half, pm.y + pm.half, 0},
                                                  pm.tex->id, 0, 0, 1, 1, &tint);
                         }
                        if ((int)i != best) continue;
                        static const bool traceAcquisition = std::getenv("TORCH_HUD_ACQUIRE_TRACE") != nullptr;
                        if (traceAcquisition) {
                            static std::string lastName;
                            static float lastHealth = -1.0f;
                            if (lastName != pm.name || lastHealth != pm.health) {
                                lastName = pm.name;
                                lastHealth = pm.health;
                                Console::instance().printf(LogLevel::Info, "HUD acquired: %s health=%.3f",
                                    pm.name.c_str(), pm.health);
                            }
                        }
                        // infoOffset is from the target's marker point.
                        const float ix = pm.anchorX + infoOff.x;
                        const float iy = pm.anchorY + infoOff.y;
                        float textH = 0;
                        if (hf && !pm.name.empty()) {
                            // Names read in the navHud profile's text colours (fontColors[6] is
                            // the player name colour), not the sensor group's.
                            ColorF nameColors[10];
                            profileFontColors(getProfile(ctl->profileName), nameColors);
                            if (nameColors[0].r + nameColors[0].g + nameColors[0].b <= 0.0f) nameColors[0] = {1, 1, 1, 1};
                            if (nameColors[6].r + nameColors[6].g + nameColors[6].b > 0.0f) nameColors[0] = nameColors[6];
                            textH = hf->measure(pm.name.c_str(), 1.0f).y;
                            drawTextN(hf, pm.name, ix, iy, nameColors);
                        }
                        const float by = iy + textH + 1;
                        r.drawRectFill({ix, by, 0}, {ix + rectSize.x, by + rectSize.y, 0}, {0.0f, 0.0f, 0.0f, 0.6f});
                        r.drawRectFill({ix + 1, by + 1, 0}, {ix + 1 + (rectSize.x - 2) * pm.health, by + rectSize.y - 1, 0},
                                       {pm.color.r * 0.7f, pm.color.g * 0.7f, pm.color.b * 0.7f, 0.9f});
                        // damageFrameColor outlines the health bar.
                        ColorF frame{1, 1, 1, 1};
                        if (auto f = ctl->fields.find("damageFrameColor"); f != ctl->fields.end()) parseColor(f->second, frame);
                        r.drawRectFill({ix, by, 0}, {ix + rectSize.x, by + 1, 0}, frame);
                        r.drawRectFill({ix, by + rectSize.y - 1, 0}, {ix + rectSize.x, by + rectSize.y, 0}, frame);
                        r.drawRectFill({ix, by, 0}, {ix + 1, by + rectSize.y, 0}, frame);
                        r.drawRectFill({ix + rectSize.x - 1, by, 0}, {ix + rectSize.x, by + rectSize.y, 0}, frame);
                    }
                }
                auto drawClientMarker = [&](int type, Point3F pos, const std::string& description) {
                    int markerType = -1;
                    ColorF color{0.95f,0.8f,0.25f,0.95f};
                    if (type==ClientTargetObject::AssignedTask) {
                        markerType=GuiControl::NavAssignedTask;
                        color={1.0f,0.72f,0.2f,0.95f};
                    } else if (type==ClientTargetObject::PotentialTask) {
                        markerType=GuiControl::NavPotentialTask;
                        color={0.35f,0.85f,1.0f,0.95f};
                    } else if (type==ClientTargetObject::Waypoint) {
                        markerType=GuiControl::NavClientWaypoint;
                        color={0.0f,1.0f,0.0f,std::clamp(navFloat("opacity", 1.0f), 0.0f, 1.0f)};
                    }
                    if (markerType < 0 || !ctl->navMarkerVisible[markerType]) return;
                    const Point3F world = Math::torquePointToYUp(pos);
                    const auto projection = projectMarker(world, 7.5f, true, true, true);
                    if (!projection) return;
                    const float markerX = x + projection->position.x;
                    const float markerY = y + projection->position.y;
                    Texture* markTex=r.loadTexture(navMarkerImage(markerType));
                    if (markTex&&markTex->loaded)
                        r.drawTexturedRectUV({markerX-8,markerY-8,0},{markerX+8,markerY+8,0},markTex->id,0,0,1,1,&color);
                    else
                        r.drawRectFill({markerX-4,markerY-4,0},{markerX+4,markerY+4,0},color);
                    if (renderText && hf && !description.empty()) {
                        constexpr float scale = 0.8f;
                        const auto size = hf->measure(description.c_str(), scale);
                        Point2F origin{markerX + 7, markerY - 6};
                        ColorF labelColor = color;
                        if (markerType == GuiControl::NavClientWaypoint) {
                            origin = {markerX - size.x * 0.5f, markerY + 10};
                            ColorF colors[10];
                            profileFontColors(getProfile(ctl->profileName), colors);
                            labelColor = colors[0];
                            if (labelColor.r + labelColor.g + labelColor.b <= 0.0f)
                                labelColor = {1, 1, 1, 1};
                            labelColor.a *= color.a;
                        }
                        if (projection->edge)
                            origin = insetMarkerLabel(origin.x, origin.y, size, markerY, 8.0f);
                        hf->render(description.c_str(), origin.x, origin.y, labelColor, scale);
                    }
                };
                // Viewer-created waypoints and live client commands still
                // come from the interactive HUD target list.
                for (uint32_t index = 0; index < HUDTargetList::count(); ++index) {
                    const auto* entry = HUDTargetList::entry(index);
                    const auto* target = entry ? entry->target : nullptr;
                    if (!target) continue;
                    if (target->targetId >= 0 && (game.isLiveClient() || game.activeConnection()) &&
                        !game.isClientTargetVisible(target->targetId)) continue;
                    drawClientMarker(target->type,
                        {target->lastTargetPos[0], target->lastTargetPos[1], target->lastTargetPos[2]},
                        target->text);
                }
                // A file replay is read-only; present recorded targets without
                // adding interactive tasks to the viewer's command list.
                if (game.isDemoPlaying() && !game.isLiveClient()) {
                    if (const auto* parser = game.getDemoParser()) {
                        for (const auto& marker : parser->commandHud().markers) {
                            if (!marker.visibleAt(game.getDemoTime())) continue;
                            drawClientMarker(marker.assigned ? ClientTargetObject::AssignedTask :
                                ClientTargetObject::PotentialTask,
                                {marker.position.x, marker.position.y, marker.position.z},
                                stripTextColorBytes(marker.text));
                        }
                    }
                }
            }
        } else {
            // Generic HUD: transparent background, render text
            bool opaque = false;
            if (prof) {
                auto fi = prof->fields.find("fontColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), tc);
                auto fsi = prof->fields.find("fontSize"); if (fsi != prof->fields.end()) fontSize = (float)fsi->second.toDouble();
                auto fti = prof->fields.find("fontType"); if (fti != prof->fields.end()) hf = r.getFont(fti->second.toString().c_str(), (int)fontSize);
                auto oi = prof->fields.find("opaque");
                if (oi != prof->fields.end()) { std::string ov = oi->second.toString(); if (ov == "true" || ov == "1") opaque = true; }
            }
            if (opaque)
                r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.1f,0.1f,0.15f,0.6f});
            std::string displayText = ctl->text;
            bool underDashboard = false;
            for (auto* parent = ctl->parent; parent; parent = parent->parent) {
                if (parent->name == "dashboardHud") {
                    underDashboard = true;
                    break;
                }
            }
            if (underDashboard && (ctl->name == "vSpeedText" || ctl->name == "vAltitudeText")) {
                const GhostEntry* ghost = nullptr;
                if (Engine::instance().game().isDemoPlaying()) {
                    if (auto* parser = Engine::instance().game().getDemoParser())
                        ghost = parser->getGhostTracker().getGhost(
                            Engine::instance().game().getControlGhostIndex());
                } else {
                    ghost = Engine::instance().game().getLiveGhost(
                        Engine::instance().game().getControlGhostIndex());
                }
                if (ghost && ctl->name == "vAltitudeText") {
                    displayText = std::to_string((int)std::lround(ghost->position.z));
                } else if (ghost && ghost->hasVelocity) {
                    Vec3 velocity = ghost->velocity;
                    if (ghost->hasLinearMomentum && Engine::instance().game().isDemoPlaying()) {
                        if (auto* parser = Engine::instance().game().getDemoParser()) {
                            float mass = 200.0f;
                            const auto dataBlock = parser->getInitialBlock().dataBlocks.find(
                                (uint32_t)ghost->datablockId);
                            if (dataBlock != parser->getInitialBlock().dataBlocks.end()) {
                                const auto massField = dataBlock->second.data.find("mass");
                                if (massField != dataBlock->second.data.end()) {
                                    const float parsedMass = (float)std::atof(massField->second.c_str());
                                    if (parsedMass > 0.0f) mass = parsedMass;
                                }
                            }
                            velocity = {ghost->linearMomentum.x / mass,
                                        ghost->linearMomentum.y / mass,
                                        ghost->linearMomentum.z / mass};
                        }
                    }
                    const float speed = std::sqrt(velocity.x * velocity.x +
                                                  velocity.y * velocity.y +
                                                  velocity.z * velocity.z);
                    displayText = std::to_string((int)std::lround(speed * 3.6f));
                }
            }
            if (hf && !displayText.empty()) {
                float tx = x + 4, ty = y + 2;
                hf->render(displayText.c_str(), tx, ty, tc, 1.0f);
            }
        }
    } else if (cn == "ShowTSCtrl") {
        // ShowTSCtrl::onRender: black, then the show shapes from the show camera.
        r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.0f, 0.0f, 0.0f, 1.0f});
        float sx = x, sy = y, sw = ctl->extentX, sh = ctl->extentY;
        if (clip) {
            if (sx < clip->x) { sw -= (clip->x - sx); sx = clip->x; }
            if (sy < clip->y) { sh -= (clip->y - sy); sy = clip->y; }
            if (sx + sw > clip->x + clip->w) sw = clip->x + clip->w - sx;
            if (sy + sh > clip->y + clip->h) sh = clip->y + clip->h - sy;
        }
        if (sw > 0 && sh > 0 && ShowTool::hasShapes()) {
            r.flushSpriteBatch();
            auto savedProj = r.projectionMatrix();
            auto savedView = r.view;
            const GuiScissorState savedScissor;
            GLint oldVP[4]; glGetIntegerv(GL_VIEWPORT, oldVP);
            int px, py, pw, ph;
            guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight, sx, sy, sw, sh, px, py, pw, ph);
            glViewport(px, py, pw, ph);
            glEnable(GL_SCISSOR_TEST);
            glScissor(px, py, pw, ph);
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            glClear(GL_DEPTH_BUFFER_BIT);
            GLboolean cullWasOn = glIsEnabled(GL_CULL_FACE);
            glDisable(GL_CULL_FACE);
            ShowTool::render(r, sw / std::max(1.0f, sh));
            if (cullWasOn) glEnable(GL_CULL_FACE);
            glViewport(oldVP[0], oldVP[1], oldVP[2], oldVP[3]);
            savedScissor.restore();
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            r.setProjection(savedProj);
            r.setView(savedView);
            glEnable(GL_BLEND);
        }
    } else if (cn == "GuiPlayerView") {
        // Retail leaves the shell background showing through, slightly darkened
        r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, {0.0f, 0.0f, 0.0f, 0.2f});
        // If model is set, render it
        if (!ctl->modelShape.empty()) {
            // Load shape on demand (cached)
            auto& cache = s_playerViewShapes;
            const std::string viewKey = ctl->name + "\n" + ctl->modelShape +
                                        "\n" + ctl->modelSkin;
            auto it = cache.find(viewKey);
            if (it == cache.end()) {
                DTSShape shape;
                shape.name = ctl->modelShape;
                auto& fs = Engine::instance().fs();
                std::string lower = ctl->modelShape;
                for (auto& c : lower) c = (char)tolower((unsigned char)c);
                std::vector<std::string> paths = {
                    "shapes/" + ctl->modelShape + ".dts",
                    "shapes/" + ctl->modelShape
                };
                for (auto& p : paths) {
                    auto data = fs.read(p.c_str());
                    if (!data.empty()) {
                        shape.load(data.data(), data.size());
                        break;
                    }
                }
                if (!ctl->modelSkin.empty()) shape.applySkin(ctl->modelSkin);
                cache[viewKey] = shape;
                it = cache.find(viewKey);
            }
            if (it != cache.end() && it->second.loaded) {
                auto& shape = it->second;
                // Save GL state
                auto savedProj = r.projectionMatrix();
                auto savedView = r.view;
                const GuiScissorState savedScissor;
                GLint oldVP[4]; glGetIntegerv(GL_VIEWPORT, oldVP);

                // The control's canvas rectangle (clipped to its parent).
                float sx = x, sy = y, sw = ctl->extentX, sh = ctl->extentY;

                // Clamp to parent clip
                if (clip) {
                    if (sx < clip->x) { sw -= (clip->x - sx); sx = clip->x; }
                    if (sy < clip->y) { sh -= (clip->y - sy); sy = clip->y; }
                    if (sx + sw > clip->x + clip->w) sw = clip->x + clip->w - sx;
                    if (sy + sh > clip->y + clip->h) sh = clip->y + clip->h - sy;
                }
                if (sw <= 0 || sh <= 0) return;

                // Flush queued 2D quads (incl. our own background fill) BEFORE
                // switching viewport/scissor/projection — otherwise they flush
                // later under wrong state or land on top of the 3D model.
                r.flushSpriteBatch();

                // Viewport and scissor on the control, in drawable pixels.
                int px, py, pw, ph;
                guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight, sx, sy, sw, sh, px, py, pw, ph);
                glViewport(px, py, pw, ph);
                glEnable(GL_SCISSOR_TEST);
                glScissor(px, py, pw, ph);
                glEnable(GL_DEPTH_TEST);
                glDepthMask(GL_TRUE);
                glClear(GL_DEPTH_BUFFER_BIT);

                // Set perspective projection — use the engine's own builder
                // (hand-rolled matrices risk row/column convention mismatches).
                // Camera pulled back along -Z via the view matrix.
                MatrixF persp;
                const float previewAspect = sw / std::max(1.0f, sh);
                persp.perspective(Math::DEG2RAD(Math::horizontalFovToVertical(90.0f,
                                                                               previewAspect)),
                                  previewAspect, 0.1f, 100.0f);
                r.setProjection(persp);
                MatrixF viewM; viewM = MatrixF{}; viewM.setTranslation({0, 0, -2.3f});
                r.setView(viewM);

                // Measure the rendered bind pose once. Skinned vertices are in
                // shape space after skinning, while rigid meshes use node space.
                auto [boundsIt, newBounds] = s_playerViewBounds.try_emplace(viewKey);
                if (newBounds) {
                    Point3F mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f};
                    bool found = false;
                    auto includeMesh = [&](int32_t mi) {
                        if (mi < 0 || mi >= (int32_t)shape.meshes.size()) return;
                        auto& mesh = shape.meshes[mi];
                        const bool skinned = mi < (int32_t)shape.skins.size() &&
                                             shape.skins[mi].hasSkin;
                        if (skinned)
                            updateSkinnedMesh(mesh, shape.skins[mi], shape.defaultTransforms,
                                              shape.defaultTransforms);
                        MatrixF transform; transform.identity();
                        if (!skinned && mesh.nodeIndex >= 0 &&
                            mesh.nodeIndex < (int)shape.defaultTransforms.size())
                            transform = shape.defaultTransforms[mesh.nodeIndex];
                        for (const auto& vertex : mesh.vertices) {
                            Point3F p = transform.transform(vertex.pos);
                            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) continue;
                            mn.x = std::min(mn.x, p.x); mx.x = std::max(mx.x, p.x);
                            mn.y = std::min(mn.y, p.y); mx.y = std::max(mx.y, p.y);
                            mn.z = std::min(mn.z, p.z); mx.z = std::max(mx.z, p.z);
                            found = true;
                        }
                    };
                    if (!shape.details.empty() && !shape.details[0].meshIndices.empty())
                        for (int32_t mi : shape.details[0].meshIndices) includeMesh(mi);
                    else
                        for (int32_t mi = 0; mi < (int32_t)shape.meshes.size(); ++mi) includeMesh(mi);
                    if (found) {
                        boundsIt->second.center = {(mn.x + mx.x)*0.5f, (mn.y + mx.y)*0.5f, (mn.z + mx.z)*0.5f};
                        float dx = mx.x-mn.x, dy = mx.y-mn.y, dz = mx.z-mn.z;
                        boundsIt->second.radius = std::max(0.001f, 0.5f * std::sqrt(dx*dx + dy*dy + dz*dz));
                    }
                }
                const Point3F center = boundsIt->second.center;
                // Fit a sphere inside the narrower field of view so orbiting
                // keeps the entire player in the preview.
                const float halfFov = std::atan(std::min(1.0f, std::tan(0.5f *
                    Math::DEG2RAD(Math::horizontalFovToVertical(90.0f, previewAspect)))));
                float fitScale = 2.3f * std::sin(halfFov) / boundsIt->second.radius;
                fitScale *= ctl->modelZoom;

                // Orbit transform
                MatrixF ry; ry.setRotationY(ctl->modelYaw);
                MatrixF rx; rx.setRotationX(ctl->modelPitch);
                MatrixF sc2; sc2.setScale({fitScale, fitScale, fitScale});
                MatrixF tr; tr.setTranslation({-center.x, -center.y, -center.z});
                // Native DTS vertices have the loader's y/z mirror; use the
                // same proper native model-frame correction as -shapeviewer.
                // Omitting it made stock player bodies face/move in the wrong
                // local frame even though the DTS itself loaded successfully.
                MatrixF model = ry * rx * (shape.nativeDTS ? Math::nativeDtsFrame() : MatrixF{}) *
                                shape.upOrientation() * sc2 * tr;
                r.setModel(model);

                static std::set<std::string> reportedPlayerViews;
                const bool diagnoseView = std::getenv("TORCH_PLAYER_VIEW_DIAG") &&
                                          reportedPlayerViews.insert(viewKey).second;
                GLuint sampleQuery = 0;
                if (diagnoseView) {
                    glGenQueries(1, &sampleQuery);
                    if (sampleQuery) glBeginQuery(GL_SAMPLES_PASSED, sampleQuery);
                }
                // Render the shape
                auto* defShader = ShaderManager::getDefaultShader();
                if (defShader) defShader->bind();
                // GUI pass runs with culling disabled; don't let a leaked
                // GL_CULL_FACE from earlier code discard the model's faces.
                GLboolean modelCullWasOn = glIsEnabled(GL_CULL_FACE);
                glDisable(GL_CULL_FACE);
                if (ctl->modelSequence >= 0 && ctl->modelSequence < (int)shape.animations.size()) {
                    const auto& sequence = shape.animations[(size_t)ctl->modelSequence];
                    if (!ctl->modelLoop && sequence.duration > 0.0f && ctl->modelAnimTime >= sequence.duration)
                        ctl->modelAnimTime = sequence.duration * 0.9999f;
                    shape.renderAnimation(sequence.name.c_str(), ctl->modelAnimTime);
                }
                else
                    shape.render(0);
                if (sampleQuery) {
                    glEndQuery(GL_SAMPLES_PASSED);
                    GLuint samples = 0;
                    glGetQueryObjectuiv(sampleQuery, GL_QUERY_RESULT, &samples);
                    glDeleteQueries(1, &sampleQuery);
                    Console::instance().printf(LogLevel::Info,
                        "Player preview %s: %u visible samples",
                        ctl->modelShape.c_str(), samples);
                }
                std::string weaponName = "weapon_disc.dts";
                std::string modelLower = ctl->modelShape;
                for (char& c : modelLower) c = (char)std::tolower((unsigned char)c);
                if (modelLower.find("heavy") != std::string::npos)
                    weaponName = "weapon_mortar.dts";
                else if (modelLower.find("medium") != std::string::npos)
                    weaponName = "weapon_plasma.dts";
                auto weaponIt = s_playerViewWeapons.find(weaponName);
                if (weaponIt == s_playerViewWeapons.end()) {
                    DTSShape weapon;
                    weapon.name = weaponName;
                    auto data = Engine::instance().fs().read(("shapes/" + weaponName).c_str());
                    if (!data.empty()) weapon.load(data.data(), data.size());
                    weaponIt = s_playerViewWeapons.emplace(weaponName, std::move(weapon)).first;
                }
                auto& playerViewWeapon = weaponIt->second;
                if (playerViewWeapon.loaded) {
                    int playerMount = shape.findNode("mount0");
                    if (playerMount < 0) playerMount = shape.findNode("mount1");
                    int weaponMount = playerViewWeapon.findNode("Mountpoint");
                    if (weaponMount < 0) weaponMount = playerViewWeapon.findNode("mount0");
                    MatrixF weaponModel = model;
                    if (playerMount >= 0 && weaponMount >= 0 &&
                        playerMount < (int)shape.defaultTransforms.size() &&
                        weaponMount < (int)playerViewWeapon.defaultTransforms.size()) {
                        weaponModel = model * shape.defaultTransforms[playerMount] *
                            playerViewWeapon.defaultTransforms[weaponMount].inverse();
                    }
                    r.setModel(weaponModel);
                    playerViewWeapon.render(0);
                }
                if (modelCullWasOn) glEnable(GL_CULL_FACE);

                // Restore GL state
                glViewport(oldVP[0], oldVP[1], oldVP[2], oldVP[3]);
                savedScissor.restore();
                glDisable(GL_DEPTH_TEST);
                glDepthMask(GL_FALSE);
                r.setProjection(savedProj);
                r.setView(savedView);
                glEnable(GL_BLEND);
            }
        }
        return; // GuiPlayerView has no children
    } else {
        // Generic GuiControl with profile-aware fill and text
        ColorF gc{0.2f, 0.2f, 0.25f, 1.0f};
        ColorF tc{1,1,1,1};
        float fontSize = 14.0f;
        Font* gf = r.getFont();
        float textOfsX = 4, textOfsY = 0;
        std::string justify = "left";
        auto* prof = getProfile(ctl->profileName);
        if (prof) {
            auto fi = prof->fields.find("fillColor"); if (fi != prof->fields.end()) parseColor(fi->second.toString(), gc);
            auto fci = prof->fields.find("fontColor"); if (fci != prof->fields.end()) parseColor(fci->second.toString(), tc);
            auto fsi = prof->fields.find("fontSize"); if (fsi != prof->fields.end()) fontSize = (float)fsi->second.toDouble();
            auto fti = prof->fields.find("fontType"); if (fti != prof->fields.end() && fti->second.toString()[0] != '$') gf = r.getFont(fti->second.toString().c_str(), (int)fontSize);
            auto toi = prof->fields.find("textOffset"); if (toi != prof->fields.end()) sscanf(toi->second.toString().c_str(), "%f %f", &textOfsX, &textOfsY);
            auto ji = prof->fields.find("justify"); if (ji != prof->fields.end()) justify = ji->second.toString();
        }
        bool isOpaque = false;
        if (prof) {
            auto oi = prof->fields.find("opaque");
            if (oi != prof->fields.end()) { std::string ov = oi->second.toString(); if (ov == "true" || ov == "1") isOpaque = true; }
        }
        // T2 convention: only draw background fill when opaque=true; opaque=false
        // means transparent. The fill keeps the profile's own alpha — e.g.
        // DlgBackProfile "0 0 0 160" is the modal DIM layer (alpha ~0.6), not a
        // solid blackout, so it must not be forced to a=1.
        if (isOpaque)
            r.drawRectFill({x, y, 0}, {x + ctl->extentX, y + ctl->extentY, 0}, gc);
        if (!ctl->text.empty() && gf) {
            float tx = x + textOfsX;
            float ty = y + (ctl->extentY - fontSize) * 0.5f + textOfsY;
            float tw = gf->measure(ctl->text.c_str()).x;
            if (justify == "center") tx = x + (ctl->extentX - tw) * 0.5f;
            else if (justify == "right") tx = x + ctl->extentX - tw - textOfsX;
            gf->render(ctl->text.c_str(), tx, ty, tc, 1.0f);
        }
    }

    if (cn == "GuiFrameSetCtrl") {
        const float borderWidth = std::max(0.0f, (float)std::atof(
            GuiShared::field(*ctl, "borderWidth", "4").c_str()));
        const std::string defaultMode = GuiShared::field(*ctl, "borderEnable", "dynamic");
        ColorF borderColor{0.8f,0.8f,0.8f,0.8f};
        const std::string color = GuiShared::field(*ctl, "borderColor");
        if (!color.empty()) parseColor(color, borderColor);
        auto drawBorder = [&](const char* prefix, int index, float x0, float y0, float x1, float y1) {
            const std::string mode = GuiShared::field(*ctl,
                (std::string(prefix) + std::to_string(index)).c_str(), defaultMode);
            if (mode == "alwaysOff" || mode == "0" || strcasecmp(mode.c_str(), "false") == 0 || borderWidth <= 0)
                return;
            r.drawRectFill({x0,y0,0},{x1,y1,0},borderColor);
        };
        const auto columns = frameSetOffsets(ctl, "columns");
        const auto rows = frameSetOffsets(ctl, "rows");
        for (size_t i = 1; i < columns.size(); ++i) {
            const float center = x + columns[i];
            drawBorder("frameBorder", (int)i, center-borderWidth*0.5f, y,
                       center+borderWidth*0.5f, y+ctl->extentY);
        }
        for (size_t i = 1; i < rows.size(); ++i) {
            const float center = y + rows[i];
            drawBorder("frameBorder", (int)i, x, center-borderWidth*0.5f,
                       x+ctl->extentX, center+borderWidth*0.5f);
        }
    }

    // Render children (propagate scroll offset). GuiControl::renderChildControls
    // clips each child to its parent; only a child reaching outside needs it
    // (a scrolling strip in a window, like the beta horizontal compass).
    bool overflow = false;
    for (const auto* child : ctl->children)
        if (child && child->visible &&
            (child->posX < 0 || child->posY < 0 || child->posX + child->extentX > ctl->extentX ||
             child->posY + child->extentY > ctl->extentY)) { overflow = true; break; }
    if (overflow && cn != "GuiCanvas" && ctl != canvas) {
        ClipRect box{x, y, ctl->extentX, ctl->extentY};
        if (clip) {
            const float right = std::min(box.x + box.w, clip->x + clip->w);
            const float bottom = std::min(box.y + box.h, clip->y + clip->h);
            box.x = std::max(box.x, clip->x);
            box.y = std::max(box.y, clip->y);
            box.w = right - box.x;
            box.h = bottom - box.y;
        }
        if (box.w <= 0.0f || box.h <= 0.0f) return;
        r.flushSpriteBatch();
        const GuiScissorState saved;
        int sx, sy, sw, sh;
        guiLogicalToScissor(s_renderViewport, s_renderDrawableHeight, box.x, box.y, box.w, box.h, sx, sy, sw, sh);
        glEnable(GL_SCISSOR_TEST);
        glScissor(sx, sy, sw, sh);
        for (auto* child : ctl->children)
            renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, &box);
        r.flushSpriteBatch();
        saved.restore();
        return;
    }
    for (auto* child : ctl->children)
        renderControlRec(gr, child, canvas, scrollOfsX, scrollOfsY, clip);
}

// GuiControlProfile soundButtonDown / soundButtonOver name an AudioProfile
// that plays when the control is pressed or the pointer enters it.
static bool hasProfileSound(const GuiControl* ctl, const char* field) {
    if (!ctl) return false;
    ScriptObject* prof = getProfile(ctl->profileName);
    if (!prof) return false;
    auto it = prof->fields.find(field);
    return it != prof->fields.end() && !it->second.toString().empty();
}

// Frontmost control under the pointer whose profile has a rollover sound,
// and the one that last played it: the sound fires only when this changes.
static const GuiControl* s_hoverSoundCandidate = nullptr;
static const GuiControl* s_hoverSoundPlayed = nullptr;

static void playProfileSound(const GuiControl* ctl, const char* field) {
    if (!ctl) return;
    ScriptObject* prof = getProfile(ctl->profileName);
    if (!prof) return;
    auto it = prof->fields.find(field);
    if (it == prof->fields.end()) return;
    const std::string sound = it->second.toString();
    if (sound.empty()) return;
    Console::instance().execute(("alxPlay(" + sound + ",0,0,0);").c_str());
}

void GuiRenderer::update(float dt) {
    updateFades(dt);
    ShowTool::advance(dt);
    std::function<void(GuiControl*)> advanceModelAnimations = [&](GuiControl* control) {
        if (!control) return;
        if (control->modelSequence >= 0 && control->modelAnimate) control->modelAnimTime += dt;
        for (auto* child : control->children) advanceModelAnimations(child);
    };
    for (auto* dialog : dialogStack) advanceModelAnimations(dialog);
    if (canvas) advanceModelAnimations(canvas);
    // Clear hover states each frame
    std::function<void(GuiControl*)> clearHover = [&](GuiControl* ctl) {
        ctl->previousHovered = ctl->hovered;
        ctl->hovered = false;
        ctl->hoveredTab = -1;
        ctl->hoveredItem = -1;
        if (!ctl->menuOpen) ctl->soundHoverItem = -1;
        for (auto* c : ctl->children) clearHover(c);
    };
    for (auto* d : dialogStack) clearHover(d);
    if (canvas) clearHover(canvas);
    // Apply hover states from mouse position each frame.
    // Hit-test from topmost overlay down to content so the frontmost control gets hover.
    auto& plat = Engine::instance().platform();
    int mx = 0, my = 0;
    mapMouse(plat.input().mouseX, plat.input().mouseY, mx, my);
    s_hoverSoundCandidate = nullptr;
    std::function<void(GuiControl*)> applyHover = [&](GuiControl* ctl) {
        if (!ctl) return;
        float ax = ctl->posX, ay = ctl->posY;
        for (auto* p = ctl->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
        if (mx >= ax && my >= ay && mx < ax + ctl->extentX && my < ay + ctl->extentY) {
            ctl->hovered = true;
            if (ctl->visible && hasProfileSound(ctl, "soundButtonOver")) s_hoverSoundCandidate = ctl;
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = ctl->name +
                    (ctl->previousHovered ? "::onMouseMove" : "::onMouseEnter");
                if (ts->hasFunction(callback))
                    ts->callFunction(callback,
                        {VMValue(ctl->name), VMValue(mx), VMValue(my)});
            }
            if (ctl->className == "ShellTabGroupCtrl" || ctl->className == "GuiTabBookCtrl") {
                float tabX = ax + 2;
                const float tabH = 29;
                // Get the tab font from the profile (consistent with render path)
                if (my >= ay && my < ay + tabH && mx >= tabX) {
                    // Layout MUST match render/hit-test: fixed-width tabs
                    // (maxTabWidth) separated by tabSpacing — or compact
                    // text-sized buttons for the lnch_Tab launch style.
                    float maxTabW, tabSpacing;
                    tabLayoutParams(ctl, maxTabW, tabSpacing);
                    bool lsT = launchStyleTabs(ctl);
                    for (int ti = 0; ti < (int)ctl->tabs.size(); ti++) {
                        if (ctl->tabs[ti].text.empty()) continue; // blank filler tabs aren't interactive
                        float tw = lsT ? launchTabWidth(ctl, ti, maxTabW) : maxTabW;
                        if (mx >= tabX && mx < tabX + tw) {
                            ctl->hoveredTab = ti;
                            break;
                        }
                        tabX += tw + tabSpacing;
                    }
                }
            }
            if (ctl->className == "ShellLaunchMenu" && ctl->menuOpen && !ctl->menuItems.empty()) {
                float popX, popY, popW, popH, lineH;
                launchPopupGeometry(ctl, ax, ay, popX, popY, popW, popH, lineH);
                if (mx >= popX && mx < popX + popW && my >= popY + 1.0f && my < popY + 1.0f + lineH * (float)ctl->menuItems.size()) {
                    ctl->hoveredItem = (int)((my - popY - 1.0f) / lineH);
                }
            }
            if (ctl->className == "ShellLaunchMenu" && ctl->menuOpen) {
                if (ctl->hoveredItem >= 0 && ctl->hoveredItem != ctl->soundHoverItem) playProfileSound(ctl, "soundButtonOver");
                ctl->soundHoverItem = ctl->hoveredItem;
            }
            if (ctl->className == "GuiPopUpMenuCtrl" && ctl->menuOpen && !ctl->menuItems.empty()) {
                ctl->hoveredItem = popupDropdownGeometry(ctl,ax,ay).rowAt(mx,my);
            }
            if (ctl->className == "GuiPopUpMenuCtrl" && ctl->menuOpen) {
                if (ctl->hoveredItem >= 0 && ctl->hoveredItem != ctl->soundHoverItem) playProfileSound(ctl, "soundButtonOver");
                ctl->soundHoverItem = ctl->hoveredItem;
            }
            // Stop hover walk at children: parent hover stays true, children can have own hover
        }
        for (auto* c : ctl->children) applyHover(c);
    };
    // Walk dialogs from bottom to top so topmost dialog's children win
    if (canvas) {
        for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it)
            applyHover(*it);
    }
    if (s_hoverSoundCandidate != s_hoverSoundPlayed) {
        if (s_hoverSoundCandidate) playProfileSound(s_hoverSoundCandidate, "soundButtonOver");
        s_hoverSoundPlayed = s_hoverSoundCandidate;
    }
    std::function<void(GuiControl*)> dispatchMouseLeave = [&](GuiControl* ctl) {
        if (!ctl) return;
        if (ctl->previousHovered && !ctl->hovered) {
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = ctl->name + "::onMouseLeave";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(ctl->name), VMValue(mx), VMValue(my)});
            }
        }
        for (auto* child : ctl->children) dispatchMouseLeave(child);
    };
    for (auto* dialog : dialogStack) dispatchMouseLeave(dialog);
    if (canvas) dispatchMouseLeave(canvas);
    double now = Engine::instance().timer().now();
    // Collect expired events first, then execute after erasing
    // (execution may add new events, invalidating iterators)
    std::vector<std::string> toRun;
    size_t writeIdx = 0;
    for (size_t i = 0; i < events.size(); i++) {
        if (now >= events[i].triggerTime) {
            toRun.push_back(events[i].command);
        } else {
            if (writeIdx != i) events[writeIdx] = std::move(events[i]);
            writeIdx++;
        }
    }
    events.resize(writeIdx);
    for (auto& cmd : toRun)
        Console::instance().execute(cmd.c_str());
}

void GuiRenderer::addSchedule(double delay, const std::string& command) {
    ScheduledEvent ev;
    ev.triggerTime = Engine::instance().timer().now() + delay;
    ev.command = command;
    events.push_back(ev);
}

FadeState* GuiRenderer::getFadeState(const GuiControl* ctl, bool createIfMissing) {
    auto it = fadeStates.find(ctl->name);
    if (it != fadeStates.end())
        return &it->second;
    if (!createIfMissing) return nullptr;
    FadeState fs;
    fs.elapsed = 0.0;
    fs.fadeTime = 2.0;
    fs.fadeOut = true;
    fs.done = false;
    fs.currentAlpha = 0.0;
    auto r = fadeStates.insert({ctl->name, fs});
    return &r.first->second;
}

void GuiRenderer::updateFades(float dt) {
    // Update all active GuiFadeinBitmapCtrl fade animations
    for (size_t i = 0; i < dialogStack.size(); i++) {
        auto* dlg = dialogStack[i];
        if (!dlg || dlg->className != "GuiFadeinBitmapCtrl") continue;
        FadeState* fs = getFadeState(dlg, true);
        if (fs->done) continue;
        fs->elapsed += dt;

        // Parse fadeTime from control (default 2000 ms)
        float fadeTime = 2.0f;
        auto* obj = dlg->scriptObject();
        if (obj) {
            auto fi = obj->fields.find("fadeTime");
            if (fi != obj->fields.end())
                fadeTime = fi->second.toFloat() / 1000.0f;
        }

        float halfTime = fadeTime * 0.5f;
        if (fs->elapsed < halfTime) {
            // Fade in: 0 -> 1
            fs->currentAlpha = fs->elapsed / halfTime;
        } else if (fs->fadeOut && fs->elapsed < fadeTime) {
            // Fade out: 1 -> 0
            fs->currentAlpha = 1.0f - (fs->elapsed - halfTime) / halfTime;
        } else if (fs->elapsed >= fadeTime) {
            fs->currentAlpha = fs->fadeOut ? 0.0f : 1.0f;
            fs->done = true;
            // Set done=true on the script object so TS can detect it
            if (obj) {
                obj->fields["done"] = VMValue("1");
                obj->fields["skip"] = VMValue("1"); // skip AVI intro, go straight to StartLoginProcess
            }
            // T2 splash behavior: once the fade-out completes the intro dialog
            // pops itself. Nothing in the script side does that for us, so a
            // finished GuiFadeinBitmapCtrl removes itself from the stack —
            // otherwise its black veil lingers over the shell forever.
            if (fs->fadeOut) {
                for (size_t d = 0; d < dialogStack.size(); d++) {
                    if (dialogStack[d] == dlg) { dialogStack.erase(dialogStack.begin() + d); break; }
                }
            }
        }
    }

    // Clean up fade states for controls no longer in the stack
    for (auto it = fadeStates.begin(); it != fadeStates.end(); ) {
        bool found = false;
        for (auto* dlg : dialogStack) {
            if (dlg && dlg->name == it->first) { found = true; break; }
        }
        if (found) ++it;
        else it = fadeStates.erase(it);
    }
}

GuiControl* GuiRenderer::hitTest(GuiControl* ctl, int mx, int my) {
    if (!ctl || !ctl->visible || !ctl->active) return nullptr;
    // Like the retail pointInControl override, this display-only group
    // (including its children) must let the pointer through to the map.
    if (ctl->className == "GuiNoMouseCtrl") return nullptr;
    // Tab pages and tab frames are not click targets, but their children are.
    if (ctl->className == "GuiTabPageCtrl" || ctl->className == "ShellTabFrame") {
        const auto [x, y] = guiControlAbsolutePosition(ctl, canvas);
        if (mx >= x && mx < x + ctl->extentX && my >= y && my < y + ctl->extentY) {
            // Later-defined children are top-most (T2 z-order): test them first.
            for (auto it = ctl->children.rbegin(); it != ctl->children.rend(); ++it) {
                auto* h = hitTest(*it, mx, my); if (h) return h;
            }
        }
        return nullptr;
    }
    const auto [x, y] = guiControlAbsolutePosition(ctl, canvas);
    if (isCommanderTool(ctl)) {
        // Each 44px sprite overlaps its neighbor's glow, but stock only
        // accepts clicks in the 31px face. The glow must not steal clicks.
        const auto region = GuiShared::field(*ctl, "mouseRegion");
        float rx, ry, rw, rh;
        if (std::sscanf(region.c_str(), "%f %f %f %f", &rx, &ry, &rw, &rh) == 4 &&
            rw > 0 && rh > 0 && (mx < x + rx || mx >= x + rx + rw ||
                                 my < y + ry || my >= y + ry + rh))
            return nullptr;
    }
    float extX = ctl->extentX;
    float extY = ctl->extentY;
    if (ctl->className == "GuiListBoxCtrl" || ctl->className == "GuiTextListCtrl") {
        float headerH = 0;
        const float lineH = textListRowHeight(*ctl, &headerH);
        extY = std::max(extY, headerH + (float)ctl->listRows.size() * lineH);
    } else if (ctl->className == "GuiConsole") {
        // The console's own extent is unreliable (default 100x30); size its
        // hit area to the enclosing scroll viewport so clicks and the wheel
        // respond anywhere over the text, not just a thin top strip.
        for (auto* p = ctl->parent; p && p != canvas; p = p->parent) {
            if (p->className == "GuiScrollCtrl") { extX = p->extentX; extY = p->extentY; break; }
        }
    }
    if (mx >= x && mx < x + extX && my >= y && my < y + extY) {
        // Later-defined children are top-most (T2 z-order): test them first.
        for (auto it = ctl->children.rbegin(); it != ctl->children.rend(); ++it) {
            auto* h = hitTest(*it, mx, my); if (h) return h;
        }
        return ctl;
    }
    return nullptr;
}

GuiControl* GuiRenderer::hitTestTop(int mx, int my) {
    // A pushed DIALOG ROOT that claims the point itself (no descendant did)
    // only blocks lower layers when it is modal — modeless shells like
    // LaunchToolbarDlg must let clicks fall through their transparent areas.
    auto modalRoot = [](GuiControl* dlg) {
        ScriptObject* so = dlg->scriptObject();
        if (!so) return false;
        auto mi = so->fields.find("modal");
        return mi != so->fields.end() && mi->second.toBool();
    };
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it) {
        GuiControl* h = hitTest(*it, mx, my);
        if (!h) continue;
        // This full-screen overlay is visually transparent outside the
        // chat controls. Its root can still carry a modal script flag;
        // on the circuit it must not intercept the map or scrollbar.
        if (h == *it && h->name == "MainChatHud" &&
            isDialogActive("CommanderMapGui")) continue;
        if (h == *it && !modalRoot(*it)) continue;
        return h;
    }
    if (canvas) return hitTest(canvas, mx, my);
    return nullptr;
}

GuiControl* GuiRenderer::launchPopupAt(int mx, int my) {
    std::function<GuiControl*(GuiControl*)> findLM = [&](GuiControl* c) -> GuiControl* {
        if (!c) return nullptr;
        if (c->className == "ShellLaunchMenu" && c->menuOpen && !c->menuItems.empty()) {
            float ax = c->posX, ay = c->posY;
            for (auto* p = c->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
            float popX, popY, popW, popH, lineH;
            launchPopupGeometry(c, ax, ay, popX, popY, popW, popH, lineH);
            if (mx >= popX && mx < popX + popW && my >= popY && my < popY + popH)
                return c;
        }
        for (auto* ch : c->children) { auto* r = findLM(ch); if (r) return r; }
        return nullptr;
    };
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it) { GuiControl* r = findLM(*it); if (r) return r; }
    if (canvas) return findLM(canvas);
    return nullptr;
}

// Find an open GuiPopUpMenuCtrl dropdown item at (mx, my).
// The dropdown renders below the control, outside its normal bounding box.
GuiControl* GuiRenderer::popupMenuAt(int mx, int my) {
    std::function<GuiControl*(GuiControl*)> findPopup = [&](GuiControl* c) -> GuiControl* {
        if (!c) return nullptr;
        if (c->className == "GuiPopUpMenuCtrl" && c->menuOpen && !c->menuItems.empty()) {
            float ax = c->posX, ay = c->posY;
            for (auto* p = c->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
            if (c->visible && popupDropdownGeometry(c,ax,ay).rowAt(mx,my) >= 0) return c;
        }
        for (auto* ch : c->children) { auto* r = findPopup(ch); if (r) return r; }
        return nullptr;
    };
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it) { GuiControl* r = findPopup(*it); if (r) return r; }
    if (canvas) return findPopup(canvas);
    return nullptr;
}

// Determine which part of a GuiScrollCtrl's scrollbars (if any) sits under
// absolute screen point (mx,my). Page-track hits retain the side of the thumb
// that was clicked so a right/below-track click can advance the content.
// Geometry mirrors the draw path in renderControlRec's GuiScrollCtrl branch.
static std::string scrollBarHit(GuiControl* ctl, float ax, float ay, int mx, int my) {
    const float g = 4.0f;
    bool hasV = scrollBarShown(ctl->vScrollBarMode, ctl->contentH > ctl->extentY);
    bool hasH = scrollBarShown(ctl->hScrollBarMode, ctl->contentW > ctl->extentX);
    if (!hasV && !hasH) return "";
    float x = ax, y = ay;
    if (hasV) {
        float thickness = 16.0f, btnS = 24.0f;
        float trackX = x + ctl->extentX - g - thickness;
        float btnX = trackX - g;
        float downArrowY = ctl->extentY - g - (btnS - 2.0f * g) - (hasH ? thickness + 1.0f : 0.0f);
        float trackTop = g + (btnS - 2.0f * g);
        float trackLen = downArrowY - trackTop;
        float thumbFrac = ctl->contentH > 0 ? ctl->extentY / ctl->contentH : 1.0f;
        float capT = 7.0f, capB = 7.0f;
        float baseThumb = capT + capB - 2.0f * g; if (baseThumb < 6) baseThumb = 6;
        float thumbH = thumbFrac * trackLen; if (thumbH < baseThumb) thumbH = baseThumb; if (thumbH > trackLen) thumbH = trackLen;
        float maxScroll = std::max(ctl->contentH - ctl->extentY, 0.0f);
        float sPath = maxScroll > 0 ? ctl->scrollY / maxScroll : 0.0f;
        if (sPath < 0) sPath = 0;
        if (sPath > 1) sPath = 1;
        if (isLobbyChatScroll(ctl)) sPath = 1.0f - sPath;
        float thumbPos = trackTop + sPath * (trackLen - thumbH);
        if (thumbPos < trackTop) thumbPos = trackTop;
        if (thumbPos + thumbH > downArrowY) thumbPos = downArrowY - thumbH;
        // The arrows and track share one column at the right edge; a click elsewhere in the top or
        // bottom rows belongs to the content (a list row), not to a scroll arrow.
        if (mx >= btnX && mx < btnX + (btnS > thickness ? btnS : thickness)) {
            if (my >= y + g && my < y + g + (btnS - 2.0f * g)) return "vup";
            if (ctl->name == "CommanderTreeContainer") {
                if (my >= y + downArrowY && my < y + downArrowY + (btnS - 2.0f * g))
                    return "vdown";
            } else if (my >= y + downArrowY - (btnS - 2.0f * g) && my < y + downArrowY) {
                return "vdown";
            }
            if (my >= y + thumbPos && my < y + thumbPos + thumbH) return "vthumb";
            if (my >= y + trackTop && my < y + downArrowY)
                return my < y + thumbPos ? "vpageup" : "vpagedown";
        }
    }
    if (hasH) {
        float thickness = 16.0f, btnS = 24.0f;
        float trackY = ctl->extentY - g - thickness - 1.0f;
        float rightArrowX = ctl->extentX - g - (hasV ? thickness : 0.0f) - (btnS - 2.0f * g);
        float trackL = g + (btnS - 2.0f * g);
        float trackLen = rightArrowX - trackL;
        float thumbFrac = ctl->contentW > 0 ? ctl->extentX / ctl->contentW : 1.0f;
        float capL = 7.0f, capR = 7.0f;
        float baseThumb = capL + capR - 2.0f * g; if (baseThumb < 6) baseThumb = 6;
        float thumbW = thumbFrac * trackLen; if (thumbW < baseThumb) thumbW = baseThumb; if (thumbW > trackLen) thumbW = trackLen;
        float maxScrollX = std::max(ctl->contentW - ctl->extentX, 0.0f);
        float sPath = maxScrollX > 0 ? ctl->scrollX / maxScrollX : 0.0f;
        if (sPath < 0) sPath = 0;
        if (sPath > 1) sPath = 1;
        float thumbPos = trackL + sPath * (trackLen - thumbW);
        if (my >= y + trackY && my < y + trackY + thickness) {
            if (mx >= x && mx < x + (btnS - 2.0f * g)) return "hleft";
            if (mx >= x + rightArrowX && mx < x + rightArrowX + (btnS - 2.0f * g)) return "hright";
            if (mx >= x + thumbPos && mx < x + thumbPos + thumbW) return "hthumb";
            if (mx >= x + trackL && mx < x + rightArrowX)
                return mx < x + thumbPos ? "hpageleft" : "hpageright";
        }
    }
    return "";
}

bool GuiRenderer::handleScroll(int x, int y, int wheelDelta) {
    // When the ingame console is open, scroll it directly regardless of cursor
    // position (the console has focus: `~` opens it and deactivates relative
    // mouse). In relative-mouse games the reported cursor may be stale/centered
    // and fall outside the console's screen rect, so a position hit-test alone
    // would miss it.
    if (isDialogActive("ConsoleDlg")) {
        std::function<GuiControl*(GuiControl*)> findConsole = [&](GuiControl* c) -> GuiControl* {
            if (!c) return nullptr;
            if (c->className == "GuiConsole") return c;
            for (auto* ch : c->children) { auto* r = findConsole(ch); if (r) return r; }
            return nullptr;
        };
        GuiControl* console = findConsole(activeDialog());
        GuiControl* consScroll = console ? console->parent : nullptr;
        while (consScroll && consScroll->className != "GuiScrollCtrl") consScroll = consScroll->parent;
        if (consScroll) {
            consScroll->scrollY = guiScrollAfterWheel(consScroll->scrollY,
                                                       consScroll->contentH,
                                                       consScroll->extentY,
                                                       wheelDelta);
            return true;
        }
    }
    // Use the same topmost-layer routing as clicks. The old dialog-only pass
    // made scroll controls attached to the canvas ignore the wheel entirely.
    GuiControl* hit = hitTestTop(x, y);
    if (!hit) return false;
    GuiControl* scrollCtrl = hit;
    while (scrollCtrl) {
        if (scrollCtrl->className == "GuiScrollCtrl") {
            scrollCtrl->scrollY = guiScrollAfterWheel(scrollCtrl->scrollY,
                                                       scrollCtrl->contentH,
                                                       scrollCtrl->extentY,
                                                       isLobbyChatScroll(scrollCtrl) ? -wheelDelta : wheelDelta);
            return true;
        }
        scrollCtrl = scrollCtrl->parent;
    }
    return false;
}

bool GuiRenderer::handleInput(int x, int y, bool pressed) {
    if (!pressed) return false;
    // First: if any GuiPopUpMenuCtrl dropdown is open, check if click is on a dropdown item
    // The dropdown renders below the control, outside its bounding box, so hitTest won't find it.
    GuiControl* popupHit = popupMenuAt(x, y);
    if (popupHit) {
        // Calculate which item was clicked
        float ax = popupHit->posX, ay = popupHit->posY;
        for (auto* p = popupHit->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
        const int idx = popupDropdownGeometry(popupHit,ax,ay).rowAt(x,y);
        if (idx >= 0 && idx < (int)popupHit->menuItems.size() && !popupHit->menuItems[idx].isSeparator) {
            playProfileSound(popupHit, "soundButtonDown");
            if (popupHit->replaceMenuTextOnSelect)
                popupHit->text = popupHit->menuItems[idx].text;
            popupHit->selectedRow = idx;
            auto* ts = Engine::instance().script().ts();
            if (ts && ts->hasFunction(popupHit->name + "::onSelect"))
                ts->callFunction(popupHit->name + "::onSelect",
                    {VMValue(popupHit->name), VMValue(popupHit->menuItems[idx].id), VMValue(popupHit->menuItems[idx].text)});
        }
        popupHit->menuOpen = false;
        popupHit->hoveredItem = -1;
        return true;
    }
    if (GuiControl* context = findControl("CMContextPopup"); context && context->visible && context->menuOpen) {
        // Stock reset removes the popup dialog, hotkey action map, and its
        // temporary target. Merely hiding the generic drop-down leaks those.
        if (auto* ts = Engine::instance().script().ts())
            ts->callObjectMethod(context->name,"onCancel",{});
        return true;
    }
    // Open LAUNCH popup item click. The popup floats outside the button's
    // extent and over other controls, so it must win before any hit-test
    // handler; selecting an entry closes the menu (as retail does).
    if (GuiControl* lm = launchPopupAt(x, y)) {
        float ax = lm->posX, ay = lm->posY;
        for (auto* p = lm->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
        float popX, popY, popW, popH, lineH;
        launchPopupGeometry(lm, ax, ay, popX, popY, popW, popH, lineH);
        (void)popW;
        int idx = (int)((y - popY - 1.0f) / lineH); // +1px top frame inset
        if (idx >= 0 && idx < (int)lm->menuItems.size() && !lm->menuItems[idx].isSeparator) {
            const std::string txt = lm->menuItems[idx].text;
            const int id = lm->menuItems[idx].id;
            const std::string name = lm->name;
            playProfileSound(lm, "soundButtonDown");
            lm->menuOpen = false;
            lm->hoveredItem = -1;
            auto* ts = Engine::instance().script().ts();
            if (ts && ts->hasFunction(name + "::onSelect"))
                ts->callFunction(name + "::onSelect", {VMValue(name), VMValue(id), VMValue(txt)});
        }
        return true;
    }
    // Scrollbar clicks: any animated/fixed scrollbar (arrow buttons, track,
    // or thumb) on the topmost GuiScrollCtrl under the cursor.
    {
        // The modeless chat HUD drawn above the Command Circuit must not
        // catch clicks in its transparent dialog root.
        GuiControl* sc = hitTestTop(x, y);
        while (sc) {
            if (sc->className == "GuiScrollCtrl") {
                float ax = sc->posX, ay = sc->posY;
                for (auto* p = sc->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
                std::string sb = scrollBarHit(sc, ax, ay, x, y);
                const bool topAnchored = sc->name == "CommanderTreeContainer";
                const float step = sc->extentY * (topAnchored ? 0.1f : -0.1f);
                if (sb == "vup") sc->scrollY -= step;
                else if (sb == "vdown") sc->scrollY += step;
                else if (sb == "vpageup") sc->scrollY = guiScrollAfterPage(sc->scrollY, sc->contentH, sc->extentY, topAnchored ? -1 : 1);
                else if (sb == "vpagedown") sc->scrollY = guiScrollAfterPage(sc->scrollY, sc->contentH, sc->extentY, topAnchored ? 1 : -1);
                else if (sb == "hleft") sc->scrollX -= 8;
                else if (sb == "hright") sc->scrollX += 8;
                else if (sb == "hpageleft") sc->scrollX = guiScrollAfterPage(sc->scrollX, sc->contentW, sc->extentX, -1);
                else if (sb == "hpageright") sc->scrollX = guiScrollAfterPage(sc->scrollX, sc->contentW, sc->extentX, 1);
                else if (sb == "vthumb") {
                    sc->vThumbDragging = true;
                    sc->vThumbDragStartY = (float)y;
                    sc->vThumbStartScrollY = sc->scrollY;
                }
                else if (sb == "hthumb") {
                    sc->hThumbDragging = true;
                    sc->hThumbDragStartX = (float)x;
                    sc->hThumbStartScrollX = sc->scrollX;
                }
                if (!sb.empty()) return true;
                break;
            }
            sc = sc->parent;
        }
    }
    GuiControl* hit = nullptr;
    // Check all dialogs from top to bottom so clicks pass through transparent overlays
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it) {
        hit = hitTest(*it, x, y);
        if (!hit) continue;
        // If hit is a dialog root (no clickable class) with no onClick, skip to next
        if (hit == *it && hit->onClick == nullptr) {
            bool isClickable = hit->className == "ShellLaunchMenu" ||
                hit->className == "GuiPopUpMenuCtrl" || hit->className == "ShellTabGroupCtrl" ||
                hit->className == "GuiTabBookCtrl" ||
                hit->className == "GuiListBoxCtrl" || hit->className == "GuiTextListCtrl" ||
                hit->className == "GuiServerBrowser" || hit->className.find("Button") != std::string::npos;
            if (!isClickable) { hit = nullptr; continue; }
        }
        break;
    }
    if (!hit && canvas) hit = hitTest(canvas, x, y);
    // Close any open GuiPopUpMenuCtrl dropdown when clicking elsewhere
    // (dropdown item clicks are handled above by popupMenuAt, before hitTest)
    // Don't close when clicking ON a popup (toggle handler manages that)
    if (!hit || (hit->className != "GuiPopUpMenuCtrl" && hit->className != "ShellLaunchMenu")) {
        std::function<void(GuiControl*)> closePopups = [&](GuiControl* ctl) {
            if (!ctl) return;
            if ((ctl->className == "GuiPopUpMenuCtrl" || ctl->className == "ShellLaunchMenu") && ctl->menuOpen) {
                ctl->menuOpen = false;
                ctl->hoveredItem = -1;
            }
            for (auto* c : ctl->children) closePopups(c);
        };
        for (auto* d : dialogStack) closePopups(d);
        if (canvas) closePopups(canvas);
    }
    if (!hit) return false;
    playProfileSound(hit, "soundButtonDown");
    for (GuiControl* frameSet = hit; frameSet; frameSet = frameSet->parent) {
        if (frameSet->className != "GuiFrameSetCtrl") continue;
        const auto [frameX, frameY] = guiControlAbsolutePosition(frameSet, canvas);
        const float borderWidth = std::max(1.0f, (float)std::atof(
            GuiShared::field(*frameSet, "borderWidth", "4").c_str()));
        auto movable = [&](int index) {
            const std::string suffix = std::to_string(index);
            const std::string visible = GuiShared::field(*frameSet, ("frameBorder" + suffix).c_str(),
                GuiShared::field(*frameSet, "borderEnable", "dynamic"));
            const std::string enabled = GuiShared::field(*frameSet, ("frameMovable" + suffix).c_str(),
                GuiShared::field(*frameSet, "borderMovable", "dynamic"));
            return visible != "alwaysOff" && visible != "0" && strcasecmp(visible.c_str(), "false") != 0 &&
                   enabled != "alwaysOff" && enabled != "0" && strcasecmp(enabled.c_str(), "false") != 0;
        };
        const auto columns = frameSetOffsets(frameSet, "columns");
        for (size_t i = 1; i < columns.size(); ++i) {
            const float splitX = frameX + columns[i];
            if (movable((int)i) && std::fabs((float)x - splitX) <= borderWidth + 2.0f &&
                y >= frameY && y < frameY + frameSet->extentY) {
                frameSet->frameDragAxis = 1;
                frameSet->frameDragIndex = (int)i;
                pressedCtrl = frameSet;
                return true;
            }
        }
        const auto rows = frameSetOffsets(frameSet, "rows");
        for (size_t i = 1; i < rows.size(); ++i) {
            const float splitY = frameY + rows[i];
            if (movable((int)i) && std::fabs((float)y - splitY) <= borderWidth + 2.0f &&
                x >= frameX && x < frameX + frameSet->extentX) {
                frameSet->frameDragAxis = 2;
                frameSet->frameDragIndex = (int)i;
                pressedCtrl = frameSet;
                return true;
            }
        }
        break;
    }
    pressedCtrl = hit;
    if (auto* ts = Engine::instance().script().ts()) {
        const std::string mouseDown = hit->name + "::onMouseDown";
        if (ts->hasFunction(mouseDown))
            ts->callFunction(mouseDown, {VMValue(hit->name), VMValue(x), VMValue(y)});
    }
    // GuiPlayerView: press begins drag-to-rotate (handled in handleDrag)
    if (hit->className == "GuiPlayerView") {
        hit->modelRotating = true;
        hit->lastDragX = x;
        hit->lastDragY = y;
        return true;
    }
    // GuiServerBrowser: row selection + column header sort
    if (hit->className == "GuiServerBrowser") {
        // Compute absolute position of the control
        float ax = hit->posX, ay = hit->posY;
        for (auto* p = hit->parent; p && p != canvas; p = p->parent) {
            ax += p->posX;
            ay += p->posY;
        }
        // The same header and rows as drawn.
        float headerH = 0;
        float rowH = textListRowHeight(*hit, &headerH);
        if (headerH == 0) { headerH = 20; rowH = 18; }
        float hx = ax;
        int col = -1;
        for (size_t ci = 0; ci < hit->sbColumns.size(); ci++) {
            hx += hit->sbColumns[ci].width;
            if (x < hx) { col = ci; break; }
        }
        if (y - ay < headerH) {
            // The sort happens on release unless the press turns into a column drag.
            // Near a column's right edge: resize it instead of sorting.
            int edgeCol = -1;
            {
                float ex = ax;
                const size_t nc = std::min(hit->sbColumns.size(), hit->listColumns.size());
                for (size_t ci = 0; ci + 1 < nc; ci++) {
                    ex += hit->sbColumns[ci].width;
                    if (std::fabs((float)x - ex) <= 3.0f) { edgeCol = (int)ci; break; }
                }
            }
            if (edgeCol >= 0) {
                hit->sbResizeCol = edgeCol;
                hit->sbResizeStartX = (float)x;
            } else if (col >= 0) {
                hit->sbPressCol = col;
                hit->sbPressX = (float)x;
                hit->sbDragActive = false;
                hit->sbDropCol = col;
            }
        } else {
            const int serverIdx = (int)(hit->scrollY / rowH) + (int)((y - ay - headerH) / rowH);
            if (serverIdx >= 0 && serverIdx < (int)hit->sbServers.size() && col >= 0 &&
                serverBrowserColumnKey(*hit, (size_t)col) == "Favorite") {
                // The favorite column's star: add or remove the server through the stock script, then save.
                const auto& server = hit->sbServers[(size_t)serverIdx];
                const std::string address = server.addr.toString();
                std::string name = server.name;
                for (char& ch : name) if (ch == '"' || ch == '\\') ch = ' ';
                const bool favorite = hit->sbFavorites.count(address) != 0;
                if (auto* ts = Engine::instance().script().ts()) {
                    ts->execute((hit->name + (favorite ? ".removeFavorite(\"" + address + "\");" : ".addFavorite(\"" + name + "\", \"" + address + "\");")).c_str(),
                                "server-browser-favorite");
                    ts->execute("export(\"$pref::*\", \"prefs/ClientPrefs.cs\", false);", "server-browser-favorite-save");
                }
                if (favorite) hit->sbFavorites.erase(address); else hit->sbFavorites.insert(address);
                hit->sbSelected = serverIdx;
            } else if (serverIdx >= 0 && serverIdx < (int)hit->sbServers.size()) {
                // A second click on the same row soon after the first opens the server info window (the
                // browser's altCommand), as a double click does in retail.
                const double now = Engine::instance().timer().now();
                const bool doubleClick = serverIdx == hit->sbSelected && hit->sbLastClickRow == serverIdx &&
                                         now - hit->sbLastClickAt < 0.45;
                hit->sbLastClickRow = serverIdx;
                hit->sbLastClickAt = now;
                hit->sbSelected = serverIdx;
                if (doubleClick) {
                    ScriptEngine::instance().executeString(
                        ("GMJ_Browser.onSelect(\"" + hit->sbServers[(size_t)serverIdx].addr.toString() + "\");").c_str());
                    if (!hit->altCommand.empty()) Console::instance().execute(hit->altCommand.c_str());
                    return true;
                }
                ScriptEngine::instance().executeString(
                    ("GMJ_Browser.onSelect(\"" + hit->sbServers[serverIdx].addr.toString() + "\");").c_str());
            }
        }
        return true;
    }
    // ShellTextList / GuiListBoxCtrl: row selection
    if (hit->className == "GuiListBoxCtrl" || hit->className == "GuiTextListCtrl") {
        selectedList = hit;
        float ay = hit->posY;
        for (auto* p = hit->parent; p && p != canvas; p = p->parent) ay += p->posY;
        // Get scroll offset
        float scrollY = 0;
        GuiControl* sp = hit->parent;
        while (sp) {
            if (sp->className == "GuiScrollCtrl") {
                scrollY = sp->scrollY;
                break;
            }
            sp = sp->parent;
        }
        float headerH = 0;
        const float lineH = textListRowHeight(*hit, &headerH);
        if (y - ay < headerH) return true; // the column header
        int row = (int)std::floor((y - ay - headerH + scrollY) / lineH);
        if (row >= 0 && row < (int)hit->listRows.size()) {
            hit->selectedRow = row;
            // Logical id for the row: addRow's id (global mission id) when
            // present, else the row index (lists without parallel ids).
            int id = (row < (int)hit->listRowIds.size()) ? hit->listRowIds[row] : row;
            // Call onSelect if defined
            auto* ts = Engine::instance().script().ts();
            std::string selName = hit->name + "::onSelect";
            if (ts && ts->hasFunction(selName))
                ts->callFunction(selName, {VMValue(hit->name), VMValue(id), VMValue(hit->listRows[row])});
            if (hit->name == "OP_RemapList" && ts && ts->hasFunction(hit->name + "::doRemap"))
                ts->callFunction(hit->name + "::doRemap", {VMValue(hit->name)});
            // LobbyVoteMenu is the stock lobby's list of action links. Its
            // altCommand dispatches the selected entry (including team,
            // observer and mission-vote submenus); merely selecting the row
            // leaves every lobby action inert.
            if (hit->name == "LobbyVoteMenu" && !hit->altCommand.empty()) {
                const std::string command = hit->altCommand;
                Console::instance().execute(command.c_str());
            }
        }
        return true;
    }
    if (hit->className == "GuiTreeView" && ObjectTree::isObjectTree(*hit))
        return ObjectTree::mouseDown(*hit, (float)x, (float)y);
    if (hit->className == "GuiTreeView") {
        float ay = hit->posY;
        for (auto* p = hit->parent; p && p != canvas; p = p->parent) ay += p->posY;
        const float rowHeight = Engine::instance().renderer().getFont()
            ? Engine::instance().renderer().getFont()->charHeight + 3.0f : 16.0f;
        const int wanted = (int)((y - ay - 2.0f) / rowHeight);
        int current = 0, selected = 0;
        std::function<void(int)> findRow = [&](int parent) {
            for (const auto& item : hit->treeItems) {
                if (item.parent != parent) continue;
                if (current == wanted) selected = item.id;
                ++current;
                if (item.expanded) findRow(item.id);
            }
        };
        findRow(0);
        if (selected) {
            hit->selectedTreeItem = selected;
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = hit->name + "::onSelect";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(hit->name), VMValue(selected)});
            }
        }
        return true;
    }
    // ShellLaunchMenu: open popup on button click; select item when popup open.
    // Popup items render ABOVE the button (outside its extent) so hitTest can't
    // locate the control there — detect open popups at the click point directly.
    if (hit && hit->className == "ShellLaunchMenu") {
        if (hit->menuOpen) {
            hit->menuOpen = false; // clicked button while open -> close
        } else {
            hit->menuOpen = true;  // open the sidebar
        }
        return true;
    }
    // GuiPopUpMenuCtrl: toggle dropdown or select item
    if (hit->className == "GuiPopUpMenuCtrl") {
        if (hit->menuOpen) {
            float ax = hit->posX, ay = hit->posY;
            for (auto* p = hit->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
            float popX = ax;
            float popY = ay + hit->extentY;
            float popW = hit->extentX, lineH = 20;
            if (x >= popX && x < popX + popW && y >= popY && y < popY + lineH * (float)hit->menuItems.size()) {
                int idx = (int)((y - popY) / lineH);
                if (idx >= 0 && idx < (int)hit->menuItems.size() && !hit->menuItems[idx].isSeparator) {
                    if (hit->replaceMenuTextOnSelect)
                        hit->text = hit->menuItems[idx].text;
                    auto* ts = Engine::instance().script().ts();
                    if (ts && ts->hasFunction(hit->name + "::onSelect"))
                        ts->callFunction(hit->name + "::onSelect",
                            {VMValue(hit->name), VMValue(hit->menuItems[idx].id), VMValue(hit->menuItems[idx].text)});
                }
            }
            hit->menuOpen = false;
        } else {
            hit->menuOpen = true;
        }
        return true;
    }
    // Tab group click: determine which tab button was clicked
    if (hit->className == "ShellTabGroupCtrl" || hit->className == "GuiTabBookCtrl") {
        // Compute absolute position
        float ax = hit->posX, ay = hit->posY;
        for (auto* p = hit->parent; p && p != canvas; p = p->parent) {
            ax += p->posX;
            ay += p->posY;
        }
        const float tabH = 29;
        if (y >= ay && y < ay + tabH && x >= ax) {
            // Layout MUST match the render path: fixed-width tabs
            // (maxTabWidth) separated by tabSpacing, origin +2 — or compact
            // text-sized buttons for the lnch_Tab launch style.
            float maxTabW, tabSpacing;
            tabLayoutParams(hit, maxTabW, tabSpacing);
            bool lsT = launchStyleTabs(hit);
            float tabX = ax + 2;
            for (int ti = 0; ti < (int)hit->tabs.size(); ti++) {
                if (hit->tabs[ti].text.empty()) continue; // blank filler tabs aren't clickable
                float tw = lsT ? launchTabWidth(hit, ti, maxTabW) : maxTabW;
                if (x >= tabX && x < tabX + tw) {
                    hit->selectedTab = ti;
                    // Show/hide sibling GuiTabPageCtrl children (T3D-style page visibility)
                    int pageIdx = 0;
                    for (auto* sib : hit->children) {
                        if (sib->className == "GuiTabPageCtrl") {
                            sib->visible = (pageIdx == ti);
                            pageIdx++;
                        }
                    }
                    // Call onSelect script (handles pane visibility).
                    // T2 passes the tab's SCRIPT ID (addTab's first arg),
                    // not its vector index — GameGui.cs switches on ids 1/2/3.
                    auto* ts = Engine::instance().script().ts();
                    bool has = ts && ts->hasFunction(hit->name + "::onSelect");
                    if (ts && has)
                        ts->callFunction(hit->name + "::onSelect",
                            {VMValue(hit->name), VMValue(hit->tabs[ti].id), VMValue(hit->tabs[ti].text)});
                    return true;
                }
                tabX += tw + tabSpacing;
            }
        }
    }
    // Text edit: set focusedCtrl for keyboard input
    if (hit->className == "GuiTextEditCtrl") {
        makeFirstResponder(hit->name, true);
        return true;
    }

    // Click on non-text control clears focus — fire command on the previously focused text edit
    if (focusedCtrl && focusedCtrl->className == "GuiTextEditCtrl" && !focusedCtrl->command.empty()) {
        Console::instance().execute(focusedCtrl->command.c_str());
    }
    if (focusedCtrl) makeFirstResponder(focusedCtrl->name, false);

    // ShellSliderCtrl: start drag on click
    if (hit->className == "GuiSliderCtrl") {
        float ax = hit->posX;
        for (auto* p = hit->parent; p && p != canvas; p = p->parent) ax += p->posX;
        float barX = ax + (hit->usePlusMinus ? sliderEndLabelWidth(hit, "LOW") : 0.0f);
        float barW = hit->extentX - (hit->usePlusMinus ? sliderEndLabelWidth(hit, "LOW") + sliderEndLabelWidth(hit, "HIGH") : 0.0f);
        if (hit->usePlusMinus && x < ax + sliderEndLabelWidth(hit, "LOW")) {
            float range = hit->sliderMax - hit->sliderMin;
            float step = hit->sliderTicks > 0 ? range / (float)hit->sliderTicks : range * 0.01f;
            (void)step;
            hit->sliderValue = hit->sliderMin;
            if (!hit->command.empty()) Console::instance().execute(hit->command.c_str());
            if (!hit->altCommand.empty()) Console::instance().execute(hit->altCommand.c_str());
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = hit->name + "::onAction";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(hit->name), VMValue(hit->sliderValue)});
            }
            return true;
        }
        if (hit->usePlusMinus && x > ax + hit->extentX - sliderEndLabelWidth(hit, "HIGH")) {
            float range = hit->sliderMax - hit->sliderMin;
            float step = hit->sliderTicks > 0 ? range / (float)hit->sliderTicks : range * 0.01f;
            (void)step;
            hit->sliderValue = hit->sliderMax;
            if (!hit->command.empty()) Console::instance().execute(hit->command.c_str());
            if (!hit->altCommand.empty()) Console::instance().execute(hit->altCommand.c_str());
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = hit->name + "::onAction";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(hit->name), VMValue(hit->sliderValue)});
            }
            return true;
        }
        hit->sliderValue = guiSliderValueAt((float)x, barX, barW,
                                             hit->sliderMin, hit->sliderMax,
                                             hit->sliderTicks);
        hit->sliderDragging = true;
        if (!hit->command.empty()) Console::instance().execute(hit->command.c_str());
        if (auto* ts = Engine::instance().script().ts()) {
            const std::string callback = hit->name + "::onAction";
            if (ts->hasFunction(callback))
                ts->callFunction(callback, {VMValue(hit->name), VMValue(hit->sliderValue)});
        }
        return true;
    }
    // ShellWindowCtrl: start drag on title bar
    if (hit->className == "ShellWindowCtrl") {
        float ax = hit->posX, ay = hit->posY;
        for (auto* p = hit->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
        // The bottom-right corner resizes a window that allows it.
        if ((GuiShared::field(*hit, "resizeWidth") == "1" || GuiShared::field(*hit, "resizeHeight") == "1") &&
            x >= ax + hit->extentX - 21 && y >= ay + hit->extentY - 21) {
            hit->windowResizing = true;
            hit->resizeStartX = (float)x;
            hit->resizeStartY = (float)y;
            hit->resizeStartW = hit->extentX;
            hit->resizeStartH = hit->extentY;
            return true;
        }
        // The close button at the right end of the title tab runs the window's closeCommand.
        if (GuiShared::field(*hit, "canClose") == "1" && y - ay < 29 && x >= ax + hit->extentX - 35) {
            const std::string closeCommand = GuiShared::field(*hit, "closeCommand");
            if (!closeCommand.empty()) Console::instance().execute(closeCommand.c_str());
            return true;
        }
        if (y - ay < 29) {
            hit->windowDragging = true;
            hit->dragOffsetX = x - ax;
            hit->dragOffsetY = y - ay;
        }
        return true;
    }

    // Radio button / checkbox: handle group mutual exclusion before onClick
    bool savePrefAfterAction = false;
    auto setBoundVariable = [](const std::string& name, const VMValue& value) {
        if (auto* ts = Engine::instance().script().ts())
            ts->setGlobal(name, value);
        else
            Console::instance().setVariable(name.c_str(), value.toString().c_str());
    };
    if (hit->className == "GuiRadioCtrl") {
        if (hit->groupNum != 0) {
            // Uncheck siblings with same groupNum, then check this one
            auto* p = hit->parent;
            if (p) {
                for (auto* sib : p->children) {
                    if (sib != hit && sib->groupNum == hit->groupNum)
                        sib->checked = false;
                }
            }
        }
        hit->checked = true;
        // T2 convention: writing the radio's id to its variable console global
        // (e.g. $pref::Player::ArmorType = 1 for MEDIUM). Scripts read this to
        // determine which radio is selected.
        if (!hit->variable.empty()) {
            setBoundVariable(hit->variable, VMValue(hit->id));
            savePrefAfterAction = hit->variable.size() >= 7 &&
                strncasecmp(hit->variable.c_str(), "$pref::", 7) == 0;
        }
        if (!hit->onClick && !hit->command.empty())
            Console::instance().execute(hit->command.c_str());
    } else if (hit->className == "GuiCheckBoxCtrl") {
        hit->checked = !hit->checked;
        if (!hit->variable.empty()) {
            setBoundVariable(hit->variable, VMValue(hit->checked ? 1 : 0));
            savePrefAfterAction = hit->variable.size() >= 7 &&
                strncasecmp(hit->variable.c_str(), "$pref::", 7) == 0;
        }
    }
    if (auto* ts = Engine::instance().script().ts()) {
        const std::string action = hit->name + "::onAction";
        if (ts->hasFunction(action))
            ts->callFunction(action, {VMValue(hit->name), VMValue(hit->checked ? 1 : 0)});
    }
    if (hit->name == "CMDCenterButton" && isCommanderTool(hit)) {
        if (auto* map = CommanderMap::find()) map->centerOnPlayer();
        return true;
    }
    if (isCommanderTool(hit)) return true;
    auto saveChangedPreference = [&]() {
        if (!savePrefAfterAction) return;
        if (auto* ts = Engine::instance().script().ts())
            ts->execute("export(\"$pref::*\", \"prefs/ClientPrefs.cs\", false);",
                        "checkbox-pref-save");
    };
    if (hit->onClick) {
        hit->onClick();
        saveChangedPreference();
        return true;
    }
    if (!hit->altCommand.empty()) {
        Console::instance().execute(hit->altCommand.c_str());
        saveChangedPreference();
        return true;
    }
    saveChangedPreference();
    return false;
}

bool GuiRenderer::handleSecondaryInput(int x, int y) {
    GuiControl* hit = hitTestTop(x, y);
    if (!hit) return false;
    if (hit->className == "GuiTreeView" && ObjectTree::isObjectTree(*hit))
        return ObjectTree::rightMouseDown(*hit, (float)x, (float)y);
    if (hit->className == "GuiPlayerView") {
        hit->modelZooming = true;
        hit->lastDragY = y;
        return true;
    }
    if (auto* ts = Engine::instance().script().ts()) {
        const std::string callback = hit->name + "::onRightMouseDown";
        if (ts->hasFunction(callback)) {
            ts->callFunction(callback, {VMValue(hit->name), VMValue(0),
                                        VMValue(std::to_string(x) + " " + std::to_string(y))});
            return true;
        }
    }
    return false;
}

bool GuiRenderer::handleDrag(int x, int y) {
    if (!canvas) return false;
    // GuiPlayerView: drag to orbit the model in yaw and pitch.
    {
        std::function<bool(GuiControl*)> rotate = [&](GuiControl* c) -> bool {
            if (!c) return false;
            if (c->modelRotating && c->lastDragX >= 0) {
                c->modelYaw += (float)(x - c->lastDragX) * 0.01f;
                c->modelPitch = std::clamp(c->modelPitch + (float)(y - c->lastDragY) * 0.01f,
                                           -1.2f, 1.2f);
                c->lastDragX = x;
                c->lastDragY = y;
                return true;
            }
            for (auto* ch : c->children) if (rotate(ch)) return true;
            return false;
        };
        for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it)
            if (rotate(*it)) return true;
        if (rotate(canvas)) return true;
    }
    {
        std::function<bool(GuiControl*)> zoom = [&](GuiControl* c) -> bool {
            if (!c) return false;
            if (c->modelZooming && c->lastDragY >= 0) {
                c->modelZoom = std::clamp(c->modelZoom - (float)(y - c->lastDragY) * 0.01f,
                                          0.5f, 2.0f);
                c->lastDragY = y;
                return true;
            }
            for (auto* ch : c->children) if (zoom(ch)) return true;
            return false;
        };
        for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it)
            if (zoom(*it)) return true;
        if (zoom(canvas)) return true;
    }
    // Find any control that is being dragged
    std::function<bool(GuiControl*)> findDrag = [&](GuiControl* ctl) -> bool {
        if (!ctl) return false;
        if (ctl->frameDragAxis && ctl->frameDragIndex >= 0) {
            const auto [frameX, frameY] = guiControlAbsolutePosition(ctl, canvas);
            if (ctl->frameDragAxis == 1)
                GuiRenderer::setFrameSetColumnOffset(ctl, ctl->frameDragIndex, (int)std::lround(x - frameX));
            else
                GuiRenderer::setFrameSetRowOffset(ctl, ctl->frameDragIndex, (int)std::lround(y - frameY));
            return true;
        }
        if (ctl->sbResizeCol >= 0) {
            const float dx = (float)x - ctl->sbResizeStartX;
            const size_t rc = (size_t)ctl->sbResizeCol;
            const float before = rc < ctl->sbColumns.size() ? ctl->sbColumns[rc].width : 0;
            resizeServerBrowserColumn(*ctl, rc, before + dx);
            ctl->sbResizeStartX += rc < ctl->sbColumns.size() ? ctl->sbColumns[rc].width - before : 0;
            return true;
        }
        if (ctl->sbPressCol >= 0) {
            // Dragging a server browser column header: the column under the pointer is where it will land.
            if (!ctl->sbDragActive && std::fabs((float)x - ctl->sbPressX) > 5.0f) ctl->sbDragActive = true;
            if (ctl->sbDragActive) {
                const auto [bx, by] = guiControlAbsolutePosition(ctl, canvas);
                (void)by;
                float edge = bx;
                int drop = (int)ctl->sbColumns.size() - 1;
                for (size_t ci = 0; ci < ctl->sbColumns.size(); ++ci) {
                    edge += ctl->sbColumns[ci].width;
                    if (x < edge) { drop = (int)ci; break; }
                }
                ctl->sbDropCol = drop;
            }
            return true;
        }
        if (ctl->sliderDragging) {
            float ax = ctl->posX;
            for (auto* p = ctl->parent; p && p != canvas; p = p->parent) ax += p->posX;
            float barX = ax + (ctl->usePlusMinus ? sliderEndLabelWidth(ctl, "LOW") : 0.0f);
            float barW = ctl->extentX - (ctl->usePlusMinus ?
                sliderEndLabelWidth(ctl, "LOW") + sliderEndLabelWidth(ctl, "HIGH") : 0.0f);
            float oldVal = ctl->sliderValue;
            // Keep dragging identical to click placement.  Snapping relative
            // to zero breaks authored sliders whose minimum is non-zero.
            ctl->sliderValue = guiSliderValueAt((float)x, barX, barW,
                                                ctl->sliderMin, ctl->sliderMax,
                                                ctl->sliderTicks);
            // Fire command if value changed
            if (ctl->sliderValue != oldVal && !ctl->command.empty())
                Console::instance().execute(ctl->command.c_str());
            // Gamma and the master, music and GUI volume sliders only change
            // how the frame or the mix sounds, so they follow the drag instead
            // of waiting for the release.
            if (ctl->sliderValue != oldVal) {
                for (const char* live : {"updateGammaCorrection", "updateMasterVolume", "updateMusicVolume",
                                         "updateGuiVolume"})
                    if (ctl->altCommand.find(live) != std::string::npos) {
                        Console::instance().execute(ctl->altCommand.c_str());
                        break;
                    }
            }
            if (ctl->sliderValue != oldVal) {
                if (auto* ts = Engine::instance().script().ts()) {
                    const std::string callback = ctl->name + "::onAction";
                    if (ts->hasFunction(callback))
                        ts->callFunction(callback, {VMValue(ctl->name), VMValue(ctl->sliderValue)});
                }
            }
            return true;
        }
        if (ctl->windowResizing) {
            const float newW = GuiShared::field(*ctl, "resizeWidth") == "1" ? ctl->resizeStartW + ((float)x - ctl->resizeStartX) : ctl->extentX;
            const float newH = GuiShared::field(*ctl, "resizeHeight") == "1" ? ctl->resizeStartH + ((float)y - ctl->resizeStartY) : ctl->extentY;
            resizeControl(ctl, (int)ctl->posX, (int)ctl->posY, (int)newW, (int)newH);
            return true;
        }
        if (ctl->windowDragging) {
            float ax = ctl->posX, ay = ctl->posY;
            for (auto* p = ctl->parent; p && p != canvas; p = p->parent) { ax += p->posX; ay += p->posY; }
            const float newX = ctl->posX + (x - ax - ctl->dragOffsetX);
            const float newY = ctl->posY + (y - ay - ctl->dragOffsetY);
            // Through resizeControl, so the position the script reads (the saved window position) follows.
            resizeControl(ctl, (int)newX, (int)newY, (int)ctl->extentX, (int)ctl->extentY);
            ctl->dragOffsetX = x - (ctl->posX);
            ctl->dragOffsetY = y - (ctl->posY);
            return true;
        }
        // Scrollbar thumb drag: compute new scroll from mouse position along the track.
        if (ctl->className == "GuiScrollCtrl" && ctl->vThumbDragging) {
            float delta = (float)y - ctl->vThumbDragStartY;
            float maxScroll = ctl->contentH - ctl->extentY;
            if (maxScroll < 0) maxScroll = 0;
            // Thumb moves proportionally to its size relative to track;
            // the drag ratio is delta scaled by track length / thumb length.
            float btnS = 24.0f;
            float g = 4.0f;
            float arrowLen = btnS - 2.0f * g;
            float thickness = 16.0f;
            bool hasH = scrollBarShown(ctl->hScrollBarMode, ctl->contentW > ctl->extentX);
            float downArrowY = ctl->extentY - g - arrowLen - (hasH ? thickness + 1.0f : 0.0f);
            float trackTop = g + arrowLen;
            float trackLen = downArrowY - trackTop;
            float thumbFrac = ctl->contentH > 0 ? ctl->extentY / ctl->contentH : 1.0f;
            float thumbH = thumbFrac * trackLen;
            float baseThumb = 14.0f;
            if (thumbH < baseThumb) thumbH = baseThumb;
            if (thumbH > trackLen) thumbH = trackLen;
            float trackRange = trackLen - thumbH;
            float scrollRange = maxScroll;
            // Invert dragging for bottom-anchored views.
            std::function<bool(GuiControl*)> hasConsoleChild = [&](GuiControl* c) {
                for (auto* ch : c->children) {
                    if (ch->className.find("Console") != std::string::npos) return true;
                    if (hasConsoleChild(ch)) return true;
                }
                return false;
            };
            bool invert = isLobbyChatScroll(ctl) || hasConsoleChild(ctl);
            float dragScale = (trackRange > 0 && scrollRange > 0) ? scrollRange / trackRange : 0;
            float scrollDelta = delta * dragScale;
            if (invert) scrollDelta = -scrollDelta;
            ctl->scrollY = ctl->vThumbStartScrollY + scrollDelta;
            if (ctl->scrollY > maxScroll) ctl->scrollY = maxScroll;
            if (ctl->scrollY < 0) ctl->scrollY = 0;
            return true;
        }
        if (ctl->className == "GuiScrollCtrl" && ctl->hThumbDragging) {
            float delta = (float)x - ctl->hThumbDragStartX;
            float maxScrollX = ctl->contentW - ctl->extentX;
            if (maxScrollX < 0) maxScrollX = 0;
            float btnS = 24.0f;
            float g = 4.0f;
            float arrowLen = btnS - 2.0f * g;
            float thickness = 16.0f;
            bool hasV = scrollBarShown(ctl->vScrollBarMode, ctl->contentH > ctl->extentY);
            float rightArrowX = ctl->extentX - g - (hasV ? thickness : 0.0f) - arrowLen;
            float trackL = g + arrowLen;
            float trackLen = rightArrowX - trackL;
            float thumbFrac = ctl->contentW > 0 ? ctl->extentX / ctl->contentW : 1.0f;
            float thumbW = thumbFrac * trackLen;
            float baseThumb = 14.0f;
            if (thumbW < baseThumb) thumbW = baseThumb;
            if (thumbW > trackLen) thumbW = trackLen;
            float trackRange = trackLen - thumbW;
            float scrollRange = maxScrollX;
            float dragScale = (trackRange > 0 && scrollRange > 0) ? scrollRange / trackRange : 0;
            float scrollDelta = delta * dragScale;
            ctl->scrollX = ctl->hThumbStartScrollX + scrollDelta;
            if (ctl->scrollX > maxScrollX) ctl->scrollX = maxScrollX;
            if (ctl->scrollX < 0) ctl->scrollX = 0;
            return true;
        }
        for (auto* c : ctl->children) if (findDrag(c)) return true;
        return false;
    };
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it)
        if (findDrag(*it)) return true;
    return findDrag(canvas);
}

void GuiRenderer::handleDragRelease() {
    if (!canvas) return;
    if (pressedCtrl) {
        if (auto* ts = Engine::instance().script().ts()) {
            const std::string mouseUp = pressedCtrl->name + "::onMouseUp";
            if (ts->hasFunction(mouseUp))
                ts->callFunction(mouseUp, {VMValue(pressedCtrl->name)});
        }
        pressedCtrl = nullptr;
    }
    std::function<void(GuiControl*)> clearDrag = [&](GuiControl* ctl) {
        if (!ctl) return;
        if (ctl->sbResizeCol >= 0) {
            const size_t rc = (size_t)ctl->sbResizeCol;
            ctl->sbResizeCol = -1;
            if (auto* ts = Engine::instance().script().ts(); ts && rc < ctl->sbColumns.size()) {
                // Retail's GMJ_Browser::onColumnResize stores the width in $pref::ServerBrowser::Column[].
                ts->execute((ctl->name + ".onColumnResize(" + std::to_string(rc) + "," +
                             std::to_string((int)std::lround(ctl->sbColumns[rc].width)) + "," +
                             (rc < ctl->listColumns.size() ? std::to_string(ctl->listColumns[rc].id) : std::string("0")) +
                             ");").c_str(), "server-browser-column-resize");
                ts->execute("export(\"$pref::*\", \"prefs/ClientPrefs.cs\", false);", "server-browser-column-resize-save");
            }
        }
        if (ctl->sbPressCol >= 0) {
            const int from = ctl->sbPressCol, to = ctl->sbDropCol;
            const bool moved = ctl->sbDragActive && to >= 0 && to != from && from < (int)ctl->sbColumns.size() &&
                               to < (int)ctl->sbColumns.size() && from < (int)ctl->listColumns.size() &&
                               to < (int)ctl->listColumns.size();
            auto* ts = Engine::instance().script().ts();
            if (moved) {
                auto column = ctl->sbColumns[(size_t)from];
                auto listColumn = ctl->listColumns[(size_t)from];
                ctl->sbColumns.erase(ctl->sbColumns.begin() + from);
                ctl->listColumns.erase(ctl->listColumns.begin() + from);
                ctl->sbColumns.insert(ctl->sbColumns.begin() + to, column);
                ctl->listColumns.insert(ctl->listColumns.begin() + to, listColumn);
                if (ctl->sbSortCol == from) ctl->sbSortCol = to;
                else if (from < ctl->sbSortCol && to >= ctl->sbSortCol) --ctl->sbSortCol;
                else if (from > ctl->sbSortCol && to <= ctl->sbSortCol && ctl->sbSortCol >= 0) ++ctl->sbSortCol;
                // The stock script rewrites $pref::ServerBrowser::Column[] from the new order; saving the
                // prefs keeps the order across restarts.
                if (ts) {
                    ts->execute((ctl->name + ".onColumnRepositioned(" + std::to_string(from) + "," + std::to_string(to) + ");").c_str(),
                                "server-browser-column-move");
                    ts->execute("export(\"$pref::*\", \"prefs/ClientPrefs.cs\", false);", "server-browser-column-save");
                }
            } else if (!ctl->sbDragActive && from < (int)ctl->sbColumns.size()) {
                if (from == ctl->sbSortCol) ctl->sbSortInc = !ctl->sbSortInc;
                else { ctl->sbSortCol = from; ctl->sbSortInc = true; }
                if (ts && from < (int)ctl->listColumns.size()) {
                    ts->execute((ctl->name + ".onSetSortKey(" + std::to_string(ctl->listColumns[(size_t)from].id) + "," +
                                 (ctl->sbSortInc ? "1" : "0") + ");").c_str(), "server-browser-sort");
                    ts->execute("export(\"$pref::*\", \"prefs/ClientPrefs.cs\", false);", "server-browser-sort-save");
                }
            }
            ctl->sbPressCol = -1;
            ctl->sbDragActive = false;
            ctl->sbDropCol = -1;
        }
        // GuiSliderCtrl: command runs while dragging, altCommand on release.
        if (ctl->sliderDragging && !ctl->altCommand.empty())
            Console::instance().execute(ctl->altCommand.c_str());
        ctl->sliderDragging = false;
        ctl->windowDragging = false;
        ctl->windowResizing = false;
        ctl->modelRotating = false;
        ctl->modelZooming = false;
        ctl->vThumbDragging = false;
        ctl->hThumbDragging = false;
        ctl->frameDragAxis = 0;
        ctl->frameDragIndex = -1;
        ctl->lastDragX = -1;
        ctl->lastDragY = -1;
        for (auto* c : ctl->children) clearDrag(c);
    };
    clearDrag(canvas);
    for (auto* d : dialogStack) clearDrag(d);
}

void GuiRenderer::handleKeyboard() {
    auto& input = Engine::instance().platform().input();
    // Held keys re-fire via the OS auto-repeat events (retail repeats them too).
    auto repeated = [&](int sc) {
        for (int r : input.keyRepeatQueue) if (r == sc) return true;
        return false;
    };
    static bool prevBS = false, prevEnter = false, prevEsc = false;
    static bool prevLeft = false, prevRight = false, prevHome = false, prevEnd = false, prevDelete = false;
    static bool prevListUp = false, prevListDown = false, prevTab = false;
    // Per-key previous-state tracking for the GuiInputCtrl capture below.
    // Mirroring the engine's ESC/~ edge handling (keysDown + prevX) works even
    // when the nested script event pump clears keyPressQueue in between frames
    // (a plain queue-pop missed fast taps in deep dialog stacks).
    static bool prevAnyKey[512]{};
    static bool prevGotKey = false;
    static float prevJoystickAxes[JoystickInput::MaxAxes]{};
    static uint8_t prevJoystickHat = 0;

    // GuiInputCtrl key capture (e.g. RemapDlg's RemapInputCtrl): while the
    // topmost dialog contains a GuiInputCtrl, every freshly-pressed key is
    // forwarded to <ctrl>::onInputEvent("keyboard", keyName) and consumed, so
    // the stock script can cancel on Escape or assign the chosen key.
    GuiControl* capture = activeKeyCapture();
    if (capture) {
        // Track edges over all scancodes, including modifiers. T2 permits
        // bindings such as Left Shift for zoom and other actions.
        int hitSc = -1;
        for (int s = 0; s < 512; ++s) {
            if (input.keysDown[s] && !prevAnyKey[s]) { hitSc = s; break; }
        }
        bool gotKey = (hitSc >= 0);
        // When the capture is just starting (activeKeyCapture became true), we
        // must not mis-read keys that were already held as a fresh binding;
        // prevAnyKey is seeded by the prior no-capture frames, so only a new
        // press this frame counts.
        if (gotKey && !capture->name.empty()) {
            const char* key = scancodeToKeyName(hitSc);
            auto* ts = Engine::instance().script().ts();
            if (key[0] && ts && ts->hasFunction(capture->name + "::onInputEvent")) {
                ts->callFunction(capture->name + "::onInputEvent",
                    {VMValue(capture->name), VMValue(std::string("keyboard")), VMValue(std::string(key))});
            }
            // Consume the key: mark it handled so it does not also trigger
            // unrelated global handlers this frame, and clear the input fields
            // so no other path acts on this keypress. The consumed flag stays
            // set until the physical key is released, so global edge handlers
            // (e.g. the ~ console toggle) don't re-trigger if the keydown is
            // re-delivered after the capture dialog has already been popped.
            input.keyPressQueue.clear();
            input.keysDown[hitSc] = false;
            input.consumedSc[hitSc] = true;
            std::fill(std::begin(prevAnyKey), std::end(prevAnyKey), false);
        }
        if (!gotKey && !capture->name.empty() && input.joystickConnected) {
            auto* ts = Engine::instance().script().ts();
            auto sendJoystickCapture = [&](const std::string& action) {
                if (ts && ts->hasFunction(capture->name + "::onInputEvent"))
                    ts->callFunction(capture->name + "::onInputEvent",
                        {VMValue(capture->name), VMValue(std::string("joystick")), VMValue(action)});
            };
            if (!input.joystickButtonPressQueue.empty()) {
                const int button = input.joystickButtonPressQueue.front();
                if (button >= 0 && button < JoystickInput::MaxButtons) {
                    sendJoystickCapture("button" + std::to_string(button));
                    input.consumedJoystickButtons[button] = true;
                }
            } else {
                static constexpr const char* povNames[] = {"upov", "rpov", "dpov", "lpov"};
                if (!input.consumedJoystickHat) {
                    for (const char* name : povNames) {
                        if (JoystickInput::povPressed(input.joystickHat, name) &&
                            !JoystickInput::povPressed(prevJoystickHat, name)) {
                            sendJoystickCapture(name);
                            input.consumedJoystickHat = true;
                            break;
                        }
                    }
                }
                if (!input.consumedJoystickHat) {
                    for (int axis = 0; axis < JoystickInput::MaxAxes; ++axis) {
                        const float value = input.joystickAxes[axis];
                        if (input.consumedJoystickAxes[axis] && std::abs(value) < 0.25f)
                            input.consumedJoystickAxes[axis] = false;
                        if (input.consumedJoystickAxes[axis] || std::abs(value) < 0.65f ||
                            std::abs(prevJoystickAxes[axis]) >= 0.65f)
                            continue;
                        static constexpr const char* axisNames[] = {
                            "xaxis", "yaxis", "zaxis", "rxaxis", "ryaxis", "rzaxis",
                            "slider0", "slider1", "slider2", "slider3"
                        };
                        if (axis < (int)(sizeof(axisNames) / sizeof(axisNames[0]))) {
                            sendJoystickCapture(axisNames[axis]);
                            input.consumedJoystickAxes[axis] = true;
                            break;
                        }
                    }
                }
            }
        }
        prevGotKey = gotKey;
        // Snapshot this frame's state for edge detection next frame.
        for (int s = 0; s < 512; ++s) prevAnyKey[s] = input.keysDown[s];
        std::copy(std::begin(input.joystickAxes), std::end(input.joystickAxes),
                  std::begin(prevJoystickAxes));
        prevJoystickHat = input.joystickHat;
        prevTab = input.keysDown[SCANCODE_TAB];
        return;
    }
    // Not capturing: keep prevAnyKey in sync so a later capture doesn't treat
    // a currently-held key as a fresh binding.
    if (!prevGotKey)
        for (int s = 0; s < 512; ++s) prevAnyKey[s] = input.keysDown[s];
    prevGotKey = false;
    for (int axis = 0; axis < JoystickInput::MaxAxes; ++axis)
        if (std::abs(input.joystickAxes[axis]) < 0.25f)
            input.consumedJoystickAxes[axis] = false;
    std::copy(std::begin(input.joystickAxes), std::end(input.joystickAxes),
              std::begin(prevJoystickAxes));
    prevJoystickHat = input.joystickHat;

    // GuiCanvas: an open menu's item list takes Escape; otherwise a key the
    // first responder (a focused text edit) does not take may be a menu
    // bar's accelerator.
    {
        const bool ctrl = input.keysDown[SCANCODE_LCTRL] || input.keysDown[SCANCODE_RCTRL];
        const bool shift = input.keysDown[SCANCODE_LSHIFT] || input.keysDown[SCANCODE_RSHIFT];
        const bool alt = input.keysDown[SCANCODE_LALT] || input.keysDown[SCANCODE_RALT];
        for (size_t i = 0; i < input.keyPressQueue.size();) {
            const int sc = input.keyPressQueue[i];
            bool used = false;
            if (sc == SCANCODE_ESCAPE && GuiMenuBars::menuOpen()) {
                GuiMenuBars::closeMenus();
                used = true;
            } else {
                const char* key = scancodeToKeyName(sc);
                // GuiTextEditCtrl::onKeyDown keeps what it edits with.
                static const char* editKeys[] = {"backspace", "delete", "left", "right", "up", "down", "home",
                                                 "end", "return", "enter", "tab", "space", "escape"};
                bool editKey = key[0] && !key[1];
                for (const char* k : editKeys) editKey = editKey || strcasecmp(key, k) == 0;
                const bool textTakes = focusedCtrl && focusedCtrl->visible && !ctrl && !alt && editKey;
                used = key[0] && !textTakes && GuiMenuBars::acceleratorKey(key, ctrl, shift, alt);
            }
            if (!used) { ++i; continue; }
            input.consumedSc[sc] = true;
            input.keyPressQueue.erase(input.keyPressQueue.begin() + (long)i);
        }
    }

    // Stock shell dialogs use Tab to move through edit fields. Traverse only
    // controls owned by the active dialog, never controls hidden behind it.
    // GuiTextEditCtrl tabComplete: Tab asks the control to complete
    // (onTabComplete, "1" with Shift) instead of moving the focus.
    if (input.keysDown[SCANCODE_TAB] && !prevTab && focusedCtrl &&
        GuiShared::field(*focusedCtrl, "tabComplete") != "" &&
        GuiShared::field(*focusedCtrl, "tabComplete") != "0" &&
        strcasecmp(GuiShared::field(*focusedCtrl, "tabComplete").c_str(), "false") != 0) {
        const bool shift = input.keysDown[SCANCODE_LSHIFT] || input.keysDown[SCANCODE_RSHIFT];
        if (auto* ts = Engine::instance().script().ts())
            ts->callObjectMethod(focusedCtrl->name, "onTabComplete", {VMValue(shift ? "1" : "0")});
        input.consumedSc[SCANCODE_TAB] = true;
        input.keyPressQueue.clear();
        prevTab = true;
    }
    if (input.keysDown[SCANCODE_TAB] && !prevTab) {
        std::vector<GuiControl*> focusables;
        std::function<void(GuiControl*)> collect = [&](GuiControl* c) {
            if (!c || !c->visible || !c->active) return;
            if (c->className == "GuiTextEditCtrl") focusables.push_back(c);
            for (auto* child : c->children) collect(child);
        };
        collect(dialogStack.empty() ? canvas : dialogStack.back());
        if (!focusables.empty()) {
            std::size_t current = focusables.size();
            for (std::size_t i = 0; i < focusables.size(); ++i)
                if (focusables[i] == focusedCtrl) { current = i; break; }
            const bool backwards = input.keysDown[SCANCODE_LSHIFT] ||
                                   input.keysDown[SCANCODE_RSHIFT];
            makeFirstResponder(focusables[nextGuiFocus(current, focusables.size(), backwards)]->name, true);
        }
        input.consumedSc[SCANCODE_TAB] = true;
        input.keyPressQueue.clear();
    }

    // T2: Enter on a focused text control fires its altCommand/command/onClick
    if (focusedCtrl) {
        // Check if focused control is still valid (still in the tree)
        bool found = false;
        std::function<bool(GuiControl*)> owns = [&](GuiControl* root) {
            if (!root) return false;
            if (root == focusedCtrl) return true;
            for (auto* child : root->children)
                if (owns(child)) return true;
            return false;
        };
        for (auto* d : dialogStack) {
            if (owns(d)) { found = true; break; }
            if (found) break;
        }
        if (!found) found = owns(canvas);
        if (!found && focusedCtrl) makeFirstResponder(focusedCtrl->name, false);
    }

    if (focusedCtrl) {
        const std::string& ti = input.textInput;
        bool textChanged = false;
        GuiControl* edit = focusedCtrl;
        const bool shift = input.keysDown[SCANCODE_LSHIFT] || input.keysDown[SCANCODE_RSHIFT];
        auto clampCursor = [edit]() {
            edit->cursorPos = std::clamp(edit->cursorPos, 0, (int)edit->text.size());
            edit->blockStart = std::clamp(edit->blockStart, 0, (int)edit->text.size());
            edit->blockEnd = std::clamp(edit->blockEnd, edit->blockStart, (int)edit->text.size());
        };
        clampCursor();
        // Typing or deleting over a selected block replaces it.
        auto eraseBlock = [edit]() -> bool {
            if (edit->blockEnd <= edit->blockStart) return false;
            edit->text.erase((size_t)edit->blockStart, (size_t)(edit->blockEnd - edit->blockStart));
            edit->cursorPos = edit->blockStart;
            edit->blockStart = edit->blockEnd = 0;
            return true;
        };
        // GuiTextCtrl maxLength (255 by default); a full field plays the
        // control's deniedSound (InputDeniedSound unless set).
        int maxLength = std::atoi(GuiShared::field(*edit, "maxLength", "255").c_str());
        if (maxLength <= 0 || maxLength > 255) maxLength = 255;
        auto denied = [edit]() {
            std::string sound = GuiShared::field(*edit, "deniedSound");
            if (sound.empty()) sound = "InputDeniedSound";
            if (ScriptEngine::instance().findObject(sound.c_str()))
                Console::instance().execute(("alxPlay(" + sound + ",0,0,0);").c_str());
        };
        if (!ti.empty()) {
            for (char c : ti) {
                if (c < 0x20 || c > 0x7e) continue;
                if (eraseBlock()) textChanged = true;
                if ((int)edit->text.size() >= maxLength) { denied(); break; }
                edit->text.insert((size_t)edit->cursorPos, 1, c);
                edit->cursorPos++;
                textChanged = true;
            }
        }

        if (input.keysDown[SCANCODE_BACKSPACE] && (!prevBS || repeated(SCANCODE_BACKSPACE))) {
            if (eraseBlock()) textChanged = true;
            else if (edit->cursorPos > 0 && !edit->text.empty()) {
                edit->text.erase((size_t)edit->cursorPos - 1, 1);
                edit->cursorPos--;
                textChanged = true;
            }
        }
        if (input.keysDown[SCANCODE_LEFT] && (!prevLeft || repeated(SCANCODE_LEFT))) {
            edit->blockStart = edit->blockEnd = 0;
            if (edit->cursorPos > 0) --edit->cursorPos;
        }
        if (input.keysDown[SCANCODE_RIGHT] && (!prevRight || repeated(SCANCODE_RIGHT))) {
            edit->blockStart = edit->blockEnd = 0;
            if (edit->cursorPos < (int)edit->text.size()) ++edit->cursorPos;
        }
        // Shift+Home / Shift+End select to the start or end, as retail does.
        if (input.keysDown[SCANCODE_HOME] && (!prevHome || repeated(SCANCODE_HOME))) {
            if (shift) { edit->blockStart = 0; edit->blockEnd = edit->cursorPos; }
            else edit->blockStart = edit->blockEnd = 0;
            edit->cursorPos = 0;
        }
        if (input.keysDown[SCANCODE_END] && (!prevEnd || repeated(SCANCODE_END))) {
            if (shift) { edit->blockStart = edit->cursorPos; edit->blockEnd = (int)edit->text.size(); }
            else edit->blockStart = edit->blockEnd = 0;
            edit->cursorPos = (int)edit->text.size();
        }
        if (input.keysDown[SCANCODE_DELETE] && (!prevDelete || repeated(SCANCODE_DELETE))) {
            if (eraseBlock()) textChanged = true;
            else if (edit->cursorPos < (int)edit->text.size()) {
                edit->text.erase((size_t)edit->cursorPos, 1);
                textChanged = true;
            }
        }
        // historySize: up/down walk the entries Enter (or losing focus) saved.
        const int historySize = std::max(0, std::atoi(GuiShared::field(*edit, "historySize", "0").c_str()));
        if (textChanged) edit->historyDirty = true;
        if (historySize > 0) {
            const bool up = input.keysDown[SCANCODE_UP] && (!prevListUp || repeated(SCANCODE_UP));
            const bool down = input.keysDown[SCANCODE_DOWN] && (!prevListDown || repeated(SCANCODE_DOWN));
            if (up || down) {
                if (edit->historyDirty) { GuiRenderer::updateTextHistory(*edit, false); edit->historyDirty = false; }
                const int last = (int)edit->history.size() - 1;
                if (up) {
                    --edit->historyIndex;
                    if (edit->historyIndex >= 0 && edit->historyIndex <= last) edit->text = edit->history[(size_t)edit->historyIndex];
                    else if (edit->historyIndex < 0) edit->historyIndex = 0;
                } else {
                    ++edit->historyIndex;
                    if (edit->historyIndex > last) { edit->historyIndex = last + 1; edit->text.clear(); }
                    else edit->text = edit->history[(size_t)edit->historyIndex];
                }
                edit->cursorPos = (int)edit->text.size();
                edit->blockStart = edit->blockEnd = 0;
                input.consumedSc[up ? SCANCODE_UP : SCANCODE_DOWN] = true;
            }
        }

        // Fire command on text change (T2 convention: command fires on every edit)
        if (textChanged) {
            if (!focusedCtrl->variable.empty()) {
                Console::instance().setVariable(focusedCtrl->variable.c_str(), focusedCtrl->text.c_str());
                if (auto* ts = Engine::instance().script().ts())
                    ts->setGlobal(focusedCtrl->variable, VMValue(focusedCtrl->text));
            }
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = focusedCtrl->name + "::onTextChanged";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(focusedCtrl->name), VMValue(focusedCtrl->text)});
            }
            if (!focusedCtrl->command.empty())
                Console::instance().execute(focusedCtrl->command.c_str());
        }

        if (input.keysDown[SCANCODE_RETURN] && !prevEnter) {
            GuiRenderer::updateTextHistory(*focusedCtrl, true);
            focusedCtrl->historyDirty = false;
            if (!focusedCtrl->altCommand.empty()) {
                Console::instance().execute(focusedCtrl->altCommand.c_str());
            } else if (!focusedCtrl->command.empty()) {
                Console::instance().execute(focusedCtrl->command.c_str());
            } else if (focusedCtrl->onClick) {
                focusedCtrl->onClick();
            }
            input.consumedSc[SCANCODE_RETURN] = true;
            input.keyPressQueue.clear();
        }

        if (input.keysDown[SCANCODE_ESCAPE] && !prevEsc) {
            // escapeCommand runs instead of the default (dropping focus).
            const std::string escape = GuiShared::field(*focusedCtrl, "escapeCommand");
            if (!escape.empty()) Console::instance().execute(escape.c_str());
            else makeFirstResponder(focusedCtrl->name, false);
        }
    } else {
        if (selectedList && selectedList->visible &&
            (selectedList->className == "GuiListBoxCtrl" ||
             selectedList->className == "GuiTextListCtrl")) {
            const bool up = input.keysDown[SCANCODE_UP] && (!prevListUp || repeated(SCANCODE_UP));
            const bool down = input.keysDown[SCANCODE_DOWN] && (!prevListDown || repeated(SCANCODE_DOWN));
            if ((up || down) && !selectedList->listRows.empty()) {
                int row = selectedList->selectedRow;
                if (row < 0) row = down ? 0 : (int)selectedList->listRows.size() - 1;
                else row += down ? 1 : -1;
                row = std::clamp(row, 0, (int)selectedList->listRows.size() - 1);
                selectedList->selectedRow = row;
                const int id = row < (int)selectedList->listRowIds.size()
                    ? selectedList->listRowIds[row] : row;
                if (auto* ts = Engine::instance().script().ts()) {
                    const std::string callback = selectedList->name + "::onSelect";
                    if (ts->hasFunction(callback))
                        ts->callFunction(callback, {VMValue(selectedList->name),
                                                    VMValue(id),
                                                    VMValue(selectedList->listRows[row])});
                }
                input.consumedSc[down ? SCANCODE_DOWN : SCANCODE_UP] = true;
            }
        }
        // No text control focused: T2 fires only explicit ACCELERATORS on
        // Enter (e.g. MessageBox YES="enter") — never a random default
        // button, which leaked keystrokes into unrelated responders.
        if (input.keysDown[SCANCODE_RETURN] && !prevEnter && !dialogStack.empty()) {
            auto accOf = [](GuiControl* c) {
                ScriptObject* so = c->scriptObject();
                if (!so) return std::string();
                auto it = so->fields.find("accelerator");
                return it == so->fields.end() ? std::string() : it->second.toString();
            };
            std::function<GuiControl*(GuiControl*)> findAcc = [&](GuiControl* c) -> GuiControl* {
                if (!c) return nullptr;
                for (auto* ch : c->children) {
                    if (!ch->visible) continue;
                    std::string a = accOf(ch);
                    if (a == "enter" || a == "return") return ch;
                    if (GuiControl* r = findAcc(ch)) return r;
                }
                return nullptr;
            };
            GuiControl* b = findAcc(dialogStack.back());
            if (b) {
                if (!b->command.empty())
                    Console::instance().execute(b->command.c_str());
                else if (b->onClick)
                    b->onClick();
                input.consumedSc[SCANCODE_RETURN] = true;
                input.keyPressQueue.clear();
            }
            // A dialog owns Return even if it has no explicit accelerator.
            // This prevents the same keydown from reaching menu/game logic.
            if (!input.consumedSc[SCANCODE_RETURN]) {
                input.consumedSc[SCANCODE_RETURN] = true;
                input.keyPressQueue.clear();
            }
        }
    }

    prevBS = input.keysDown[SCANCODE_BACKSPACE];
    prevEnter = input.keysDown[SCANCODE_RETURN];
    prevEsc = input.keysDown[SCANCODE_ESCAPE];
    prevLeft = input.keysDown[SCANCODE_LEFT];
    prevRight = input.keysDown[SCANCODE_RIGHT];
    prevHome = input.keysDown[SCANCODE_HOME];
    prevEnd = input.keysDown[SCANCODE_END];
    prevDelete = input.keysDown[SCANCODE_DELETE];
    prevListUp = input.keysDown[SCANCODE_UP];
    prevListDown = input.keysDown[SCANCODE_DOWN];
    prevTab = input.keysDown[SCANCODE_TAB];
}

// Create a GuiControl from a ScriptObject (and recursively create children)
GuiControl* GuiRenderer::soToGui(const std::string& handle, GuiControl* parent) {
    ScriptObject* so = ScriptEngine::instance().findObject(handle.c_str());
    const std::string key = so ? ScriptEngine::instance().objectKey(so) : std::string();
    if (!so || !(EngineClasses::isA(so->className, "GuiControl") || so->className == "GameTSCtrl"))
        return nullptr;
    // Canonical identity: reuse the registered instance if one exists.
    {
        GuiControl*& reg = createdControls()[key];
        if (reg) {
            GuiControl* ctl = reg;
            if (parent && canvas && ctl->parent == canvas) {
                auto& cv = canvas->children;
                cv.erase(std::remove(cv.begin(), cv.end(), ctl), cv.end());
                parent->addChild(ctl);
            }
            // Snapshot child names first: soToGui() can re-enter script
            // execution (onWake etc.) which inserts into the objects map,
            // invalidating a live iterator.
            const std::vector<std::string> kidNames = guiChildren(so);
            for (auto& n : kidNames)
                if (!findControl(n)) soToGui(n, ctl);
            return ctl;
        }
    }
    GuiControl* ctl = new GuiControl;
    createdControls()[key] = ctl;
    ctl->name = so->name;
    ctl->className = normalizeGuiClassName(so->className);
    applyScriptFields(ctl, so);
    if (ctl->className == "GuiCanvas") canvas = ctl;
    bool isClickable = ctl->className.find("Button") != std::string::npos || ctl->className == "GuiCheckBoxCtrl" || ctl->className == "GuiRadioCtrl" || ctl->className == "ShellTabButton" || ctl->className == "GuiTextEditCtrl";
    if (!ctl->command.empty() && isClickable) {
        std::string cmd = ctl->command;
        ctl->onClick = [cmd]() { Console::instance().execute(cmd.c_str()); };
    }
    // Recursively create children from ScriptObjects with parent == this name
    // NOTE: children must be created BEFORE adding to parent/canvas, so that
    // findControl doesn't find this control prematurely during child creation.
    {
        const std::vector<std::string> kidNames = guiChildren(so);
        for (auto& n : kidNames) soToGui(n, ctl);
    }
    if (parent) {
        parent->addChild(ctl);
    } else if (ctl != canvas && canvas) {
        canvas->addChild(ctl);
    }
    return ctl;
}

void GuiRenderer::pushDialog(const std::string& name, int layer) {
    GuiControl* ctl = findControl(name);
    if (!ctl) {
        // Try creating the GuiControl from the ScriptObject on-the-fly
        ScriptObject* so = ScriptEngine::instance().findObject(name.c_str());
        if (so && (so->className.find("Gui") == 0 || so->className.find("Shell") == 0 || so->className.find("Hud") == 0 || so->className == "GameTSCtrl" ||
                   EngineClasses::isA(so->className, "GuiControl"))) {
            ctl = soToGui(name, nullptr);
        }
    }
    if (ctl) {
        if (name == "OptionsDlg" && !settingsCloseButtonCaptured_) {
            if (GuiControl* closeButton = findControl("LaunchToolbarCloseButton")) {
                settingsCloseButtonWasVisible_ = closeButton->visible;
                settingsCloseButtonCaptured_ = true;
                closeButton->visible = false;
                if (auto* script = closeButton->scriptObject())
                    script->fields["visible"] = VMValue(0);
            }
        }
        // If a dialog with this name is already stacked, raise it instead
        // of pushing a duplicate — duplicate entries would each draw their
        // background (e.g. DlgBackProfile's dim layer stacks). Compare by
        // name as well as pointer: duplicate .gui parses can yield
        // distinct control objects sharing one name.
        for (auto it = dialogStack.begin(); it != dialogStack.end();) {
            if (*it == ctl || (!ctl->name.empty() && (*it)->name == ctl->name))
                it = dialogStack.erase(it);
            else
                ++it;
        }
        focusBeforeDialog[ctl] = focusedCtrl;
        ctl->visible = true;
        ctl->isBaseDialog = inBaseDialogPush;
        if (!ctl->name.empty()) lastPushed[ctl->name] = ctl;
        ctl->layer = layer;
        dialogStack.insert(std::find_if(dialogStack.begin(), dialogStack.end(),
                                        [layer](const GuiControl* other) { return other && other->layer > layer; }),
                           ctl);
        // A pushed GUI owns the pointer while gameplay is running.
        if (Engine::instance().hasGame() && Engine::instance().game().state() == Game::Playing &&
            Engine::instance().hasPlatform()) {
            Engine::instance().platform().setRelativeMouse(false);
            Engine::instance().platform().showMouse(true);
        }
        callOnAddOnce(ctl);
        // Trigger onWake so script functions can populate menus, etc.
        if (auto* ts = Engine::instance().script().ts()) {
            if (ts->hasFunction(name + "::onWake")) {
                Console::instance().printf(LogLevel::Debug, "GUI: pushDialog calling onWake '%s'", name.c_str());
                ts->callFunction(name + "::onWake", {VMValue(name)});
            }
        }
        callGuiChildLifecycle(ctl, "::onWake");
        if (name == "OptionsDlg") injectTorchAudioOptions(ctl);
        Console::instance().printf(LogLevel::Debug, "GUI: pushDialog %s (stack now %zu)", name.c_str(), dialogStack.size());
        if (name == "LaunchToolbarDlg") ++launchToolbarPushes_;
        // Keep launch chrome above most dialogs, but let modal Settings
        // cover it so its background close-tab control cannot float over
        // the DONE button or the Settings title bar.
        if (name != "LaunchToolbarDlg" && name != "ConsoleDlg" && name != "OptionsDlg") {
            for (auto it = dialogStack.begin(); it != dialogStack.end(); ++it) {
                if ((*it) && (*it)->name == "LaunchToolbarDlg" && it + 1 != dialogStack.end()) {
                    GuiControl* bar = *it;
                    dialogStack.erase(it);
                    dialogStack.push_back(bar);
                    break;
                }
            }
        }
    } else {
        Console::instance().printf(LogLevel::Warn, "GUI: pushDialog '%s' not found", name.c_str());
    }
    updateCursorState();
}

void GuiRenderer::popTopDialog() {
    if (dialogStack.empty() || !dialogStack.back()) return;
    popDialog(dialogStack.back()->name);
}

void GuiRenderer::popLayer(int layer) {
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it)
        if (*it && (*it)->layer == layer) {
            popDialog((*it)->name);
            return;
        }
}

void GuiRenderer::popDialog(const std::string& name) {
    // LaunchToolbarDlg is persistent shell chrome: GameGui::onSleep pops it
    // whenever content switches, but the bar must survive SETTINGS /
    // RECORDINGS / CREDITS tours.  Hard-skip it here; it is only removed
    // when its own controls ask (e.g. leaving the shell).
    if (name == "LaunchToolbarDlg") return;
    // Remove every stacked instance of the named dialog — duplicates can
    // exist when a .gui is parsed into multiple control objects; leaving any
    // behind keeps its background (dim layer) rendering over the screen.
    bool removedSettingsDialog = false;
    for (auto it = dialogStack.begin(); it != dialogStack.end();) {
        if ((*it)->name == name || name.empty()) {
            GuiControl* removed = *it;
            removedSettingsDialog = removedSettingsDialog || removed->name == "OptionsDlg";
            GuiControl* restore = focusBeforeDialog[removed];
            // Children sleep before their parent, matching Torque's tree teardown.
            callGuiChildLifecycle(removed, "::onSleep");
            // Fire the root callback after its children have released state.
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string sleepingName = removed->name;
                if (ts->hasFunction(sleepingName + "::onSleep")) {
                    Console::instance().printf(LogLevel::Debug,
                        "GUI: popDialog calling onSleep '%s'", sleepingName.c_str());
                    ts->callFunction(sleepingName + "::onSleep", {VMValue(sleepingName)});
                }
            }
            // Drop keyboard focus if it lived inside the removed subtree —
            // a stale focusedCtrl would keep firing its command on Enter.
            auto ownsFocused = [&](GuiControl* root) {
                GuiControl* p = focusedCtrl;
                while (p) { if (p == root) return true; p = p->parent; }
                return false;
            };
            if (focusedCtrl && ownsFocused(*it)) {
                makeFirstResponder(focusedCtrl->name, false);
            }
            if (selectedList) {
                GuiControl* p = selectedList;
                while (p && p != *it) p = p->parent;
                if (p == *it) selectedList = nullptr;
            }
            it = dialogStack.erase(it);
            focusBeforeDialog.erase(removed);
            if (restore) {
                bool stillReachable = restore == canvas;
                for (GuiControl* current = restore; !stillReachable && current; current = current->parent)
                    stillReachable = std::find(dialogStack.begin(), dialogStack.end(), current) != dialogStack.end();
                if (stillReachable) makeFirstResponder(restore->name, true);
            }
            if (dialogStack.size() <= 2 && Engine::instance().hasGame() &&
                Engine::instance().game().state() == Game::Playing && Engine::instance().hasPlatform()) {
                Engine::instance().platform().setRelativeMouse(true);
                Engine::instance().platform().showMouse(false);
            }
        } else {
            ++it;
        }
    }
    if (removedSettingsDialog) restoreSettingsCloseButton();
    Console::instance().printf(LogLevel::Debug,
        "GUI: popDialog %s (stack now %zu)", name.c_str(), dialogStack.size());
    updateCursorState();
}

void GuiRenderer::clearDialogs() {
    const bool removedSettingsDialog = settingsCloseButtonCaptured_ &&
        std::any_of(dialogStack.begin(), dialogStack.end(), [](const GuiControl* dialog) {
            return dialog && dialog->name == "OptionsDlg";
        });
    const auto dialogs = dialogStack;
    for (auto it = dialogs.rbegin(); it != dialogs.rend(); ++it) {
        if (!*it) continue;
        callGuiChildLifecycle(*it, "::onSleep");
        if (auto* ts = Engine::instance().script().ts()) {
            const std::string callback = (*it)->name + "::onSleep";
            if (ts->hasFunction(callback))
                ts->callFunction(callback, {VMValue((*it)->name)});
        }
    }
    if (focusedCtrl) makeFirstResponder(focusedCtrl->name, false);
    focusedCtrl = nullptr;
    pressedCtrl = nullptr;
    selectedList = nullptr;
    std::function<void(GuiControl*)> clearDrag = [&](GuiControl* ctl) {
        if (!ctl) return;
        ctl->sliderDragging = false;
        ctl->windowDragging = false;
        ctl->modelRotating = false;
        ctl->modelZooming = false;
        ctl->vThumbDragging = false;
        ctl->hThumbDragging = false;
        ctl->frameDragAxis = 0;
        ctl->frameDragIndex = -1;
        ctl->lastDragX = ctl->lastDragY = -1;
        ctl->menuOpen = false;
        for (auto* child : ctl->children) clearDrag(child);
    };
    for (auto* dialog : dialogs) clearDrag(dialog);
    clearDrag(canvas);
    if (Engine::instance().hasPlatform()) {
        Engine::instance().platform().stopTextInput();
        // Dialog teardown is also used by disconnect and mission transitions. Do
        // not leave relative input or a hidden pointer behind for the next menu.
        Engine::instance().platform().setRelativeMouse(false);
        Engine::instance().platform().showMouse(true);
    }
    dialogStack.clear();
    lastPushed.clear();
    focusBeforeDialog.clear();
    s_openPopups.clear();
    if (removedSettingsDialog) restoreSettingsCloseButton();
}

void GuiRenderer::restoreSettingsCloseButton() {
    if (!settingsCloseButtonCaptured_) return;
    if (GuiControl* closeButton = findControl("LaunchToolbarCloseButton")) {
        closeButton->visible = settingsCloseButtonWasVisible_;
        if (auto* script = closeButton->scriptObject())
            script->fields["visible"] = VMValue(settingsCloseButtonWasVisible_ ? 1 : 0);
    }
    settingsCloseButtonCaptured_ = false;
    settingsCloseButtonWasVisible_ = false;
}

// GuiTextEditCtrl::updateHistory: a new entry unless it repeats the last;
// the oldest drops off at historySize.
void GuiRenderer::updateTextHistory(GuiControl& edit, bool moveIndex) {
    const int size = std::max(0, std::atoi(GuiShared::field(edit, "historySize", "0").c_str()));
    if (!size) return;
    if (edit.history.empty() || edit.history.back() != edit.text) {
        if ((int)edit.history.size() == size) {
            edit.history.erase(edit.history.begin());
            if (edit.historyIndex > 0) --edit.historyIndex;
        }
        edit.history.push_back(edit.text.substr(0, 255));
    }
    if (moveIndex) edit.historyIndex = (int)edit.history.size();
}

// GuiTextEditCtrl::onLoseFirstResponder: save the history, then run the
// control's validate command.
void GuiRenderer::loseTextFocus(GuiControl& edit) {
    if (edit.className != "GuiTextEditCtrl") return;
    updateTextHistory(edit, true);
    edit.blockStart = edit.blockEnd = 0;
    const std::string validate = GuiShared::field(edit, "validate");
    if (!validate.empty()) Console::instance().execute(validate.c_str());
}

bool GuiRenderer::makeFirstResponder(const std::string& name, bool focus) {
    GuiControl* ctl = findControl(name);
    if (!ctl) return false;
    if (focus) {
        for (GuiControl* current = ctl; current; current = current->parent) {
            if (!current->visible || !current->active) return false;
        }
    }
    if (!focus) {
        if (focusedCtrl == ctl) {
            loseTextFocus(*ctl);
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = ctl->name + "::onLoseFirstResponder";
                if (ts->hasFunction(callback)) ts->callFunction(callback, {VMValue(ctl->name)});
            }
            focusedCtrl = nullptr;
            if (Engine::instance().hasPlatform()) Engine::instance().platform().stopTextInput();
        }
        return true;
    }
    if (focusedCtrl && focusedCtrl != ctl) {
        loseTextFocus(*focusedCtrl);
        if (auto* ts = Engine::instance().script().ts()) {
            const std::string callback = focusedCtrl->name + "::onLoseFirstResponder";
            if (ts->hasFunction(callback)) ts->callFunction(callback, {VMValue(focusedCtrl->name)});
        }
    }
    if (focusedCtrl != ctl && ctl->className == "GuiTextEditCtrl") {
        if (Engine::instance().hasPlatform()) Engine::instance().platform().startTextInput();
    }
    focusedCtrl = ctl;
    focusedCtrl->cursorPos = (int)focusedCtrl->text.size();
    if (auto* ts = Engine::instance().script().ts()) {
        const std::string callback = ctl->name + "::onGainFirstResponder";
        if (ts->hasFunction(callback)) ts->callFunction(callback, {VMValue(ctl->name)});
    }
    return true;
}

void GuiRenderer::callOnAddOnce(GuiControl* ctl) {
    if (!ctl || onAddCalled.count(ctl->name)) return;
    onAddCalled.insert(ctl->name);
    auto* ts = Engine::instance().script().ts();
    if (ts && ts->hasFunction(ctl->name + "::onAdd"))
        // Pass the control as %this — GM_TabView::onAdd calls
        // %this.addSet(1, "gui/shll_horztabbuttonB", ...) which needs it.
        ts->callFunction(ctl->name + "::onAdd", {VMValue(ctl->name)});
    for (auto* ch : ctl->children)
        callOnAddOnce(ch);
}

void GuiRenderer::setContent(const std::string& name) {
    // A live client uses the demo playback renderer; returning to PlayGui from
    // the shell must also restore the gameplay state and full game viewport.
    if (Engine::instance().hasGame()) {
        auto& game = Engine::instance().game();
        if (LiveMovePolicy::shouldResumeLiveGameForContent(
                name, game.isLiveClient(), game.isDemoPlaying()))
            game.setState(Game::Playing);
    }

    GuiControl* ctl = soToGui(name, nullptr);
    if (!ctl) {
        Console::instance().printf(LogLevel::Warn, "GUI: setContent '%s' not found", name.c_str());
        return;
    }
    // Fire onSleep on the current content before swapping panels, mirroring
    // the T2 lifecycle where each panel manages its own pushed dialogs.
    if (!dialogStack.empty() && dialogStack.front() != canvas) {
        GuiControl* oldContent = dialogStack.front();
        std::string oldName = oldContent->name;
        auto ownsFocused = [&](GuiControl* root) {
            for (GuiControl* current = focusedCtrl; current; current = current->parent)
                if (current == root) return true;
            return false;
        };
        if (focusedCtrl && ownsFocused(oldContent))
            makeFirstResponder(focusedCtrl->name, false);
        if (auto* ts = Engine::instance().script().ts()) {
            if (ts->hasFunction(oldName + "::onSleep")) {
                callGuiChildLifecycle(oldContent, "::onSleep");
                ts->callFunction(oldName + "::onSleep", {VMValue(oldName)});
                if (!dialogStack.empty() && dialogStack.front() == oldContent)
                    dialogStack.front() = ctl;
            } else {
                callGuiChildLifecycle(oldContent, "::onSleep");
                dialogStack.front() = ctl;
            }
        } else {
            callGuiChildLifecycle(oldContent, "::onSleep");
            dialogStack.front() = ctl;
        }
    } else if (!dialogStack.empty()) {
        dialogStack.front() = ctl;
    } else {
        dialogStack.push_back(ctl);
    }
    if (!ctl->name.empty()) lastPushed[ctl->name] = ctl;
    callOnAddOnce(ctl);
    // Mark any dialogs pushed during onWake as base dialogs so ESC preserves them.
    inBaseDialogPush = true;
    const unsigned toolbarPushesBefore = launchToolbarPushes_;
    if (auto* ts = Engine::instance().script().ts()) {
        if (ts->hasFunction(name + "::onWake")) ts->callFunction(name + "::onWake", {VMValue(name)});
    }
    callGuiChildLifecycle(ctl, "::onWake");
    inBaseDialogPush = false;
    // Retail: every shell screen pushes LaunchToolbarDlg in its onWake and pops
    // it in onSleep. popDialog keeps the bar alive across switches (see there),
    // so a screen that never pushes it — LoadingGui, PlayGui — must not keep it
    // (the LAUNCH button, tabs and close X were drawn over the loading screen).
    if (launchToolbarPushes_ == toolbarPushesBefore) {
        for (auto it = dialogStack.begin(); it != dialogStack.end();) {
            if (*it && (*it)->name == "LaunchToolbarDlg") it = dialogStack.erase(it);
            else ++it;
        }
    }
    // The new screen decides the cursor (PlayGui hides it, the lobby shows it).
    updateCursorState();
}

void GuiRenderer::setContentImmediate(const std::string& name) {
    GuiControl* ctl = soToGui(name, nullptr);
    if (!ctl) return;
    const auto oldDialogs = dialogStack;
    if (auto* ts = Engine::instance().script().ts()) {
        for (auto it = oldDialogs.rbegin(); it != oldDialogs.rend(); ++it) {
            if (!*it || *it == canvas) continue;
            const std::string callback = (*it)->name + "::onSleep";
            callGuiChildLifecycle(*it, "::onSleep");
            if (ts->hasFunction(callback))
                ts->callFunction(callback, {VMValue((*it)->name)});
        }
    }
    if (focusedCtrl) makeFirstResponder(focusedCtrl->name, false);
    std::function<void(GuiControl*)> clearDrag = [&](GuiControl* current) {
        if (!current) return;
        current->sliderDragging = current->windowDragging = false;
        current->modelRotating = current->modelZooming = false;
        current->vThumbDragging = current->hThumbDragging = false;
        current->lastDragX = current->lastDragY = -1;
        for (auto* child : current->children) clearDrag(child);
    };
    for (auto* dialog : oldDialogs) clearDrag(dialog);
    clearDrag(canvas);
    if (Engine::instance().hasPlatform()) {
        if (ctl->className == "GuiTextEditCtrl")
            Engine::instance().platform().stopTextInput();
        Engine::instance().platform().setRelativeMouse(false);
        Engine::instance().platform().showMouse(true);
    }
    dialogStack.clear();
    focusedCtrl = nullptr;
    pressedCtrl = nullptr;
    selectedList = nullptr;
    focusBeforeDialog.clear();
    dialogStack.push_back(ctl);
    lastPushed[ctl->name] = ctl;
    callOnAddOnce(ctl);
    if (auto* ts = Engine::instance().script().ts()) {
        if (ts->hasFunction(name + "::onWake"))
            ts->callFunction(name + "::onWake", {VMValue(name)});
    }
    callGuiChildLifecycle(ctl, "::onWake");
    updateCursorState();
}

bool GuiRenderer::isDialogActive(const std::string& name) {
    for (auto* dlg : dialogStack)
        if (dlg->name == name) return true;
    return false;
}
GuiControl* GuiRenderer::activeKeyCapture() const {
    // The stack bottom-up is: content, base dialog(s), overlays, and finally
    // the persistent LaunchToolbarDlg chrome (kept on top). A GuiInputCtrl
    // capture lives in the topmost real overlay (e.g. RemapDlg), so search
    // from the top down but skip the non-capturing chrome bar.
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it) {
        GuiControl* top = *it;
        if (!top || top->name == "LaunchToolbarDlg") continue;
        std::vector<GuiControl*> stack = top->children;
        while (!stack.empty()) {
            GuiControl* c = stack.back(); stack.pop_back();
            if (c->className == "GuiInputCtrl") return c;
            for (auto* ch : c->children) stack.push_back(ch);
        }
    }
    return nullptr;
}

static std::vector<int> frameSetOffsets(const GuiControl* control, const char* field) {
    std::vector<int> result;
    if (!control) return result;
    std::istringstream input(GuiShared::field(*control, field));
    int value;
    while (input >> value) result.push_back(value);
    if (result.empty()) result.push_back(0);
    return result;
}

static int frameSetCellMinimum(const GuiControl* control, int cell, bool horizontal) {
    if (!control || cell < 0) return 0;
    const std::string key = "frameMinExtent" + std::to_string(cell);
    const std::string value = GuiShared::field(*control, key.c_str());
    int width = 0, height = 0;
    if (!value.empty() && std::sscanf(value.c_str(), "%d %d", &width, &height) == 2)
        return std::max(0, horizontal ? width : height);
    if (cell >= (int)control->children.size() || !control->children[(size_t)cell]) return 0;
    const auto* child = control->children[(size_t)cell];
    return std::max(0, (int)std::ceil(horizontal ? child->minExtentX : child->minExtentY));
}

static void storeFrameSetOffsets(GuiControl* control, const char* field, const std::vector<int>& offsets) {
    if (!control) return;
    std::ostringstream output;
    for (size_t i = 0; i < offsets.size(); ++i) {
        if (i) output << ' ';
        output << offsets[i];
    }
    const std::string value = output.str();
    control->fields[field] = value;
    if (auto* object = control->scriptObject()) object->fields[field] = VMValue(value);
}

bool GuiRenderer::setFrameSetColumnOffset(GuiControl* control, int index, int offset) {
    if (!control || control->className != "GuiFrameSetCtrl") return false;
    auto columns = frameSetOffsets(control, "columns");
    if (index < 0 || index >= (int)columns.size()) return false;
    const auto rows = frameSetOffsets(control, "rows");
    const int rowCount = std::max(1, (int)rows.size());
    int minBefore = 0, minAfter = 0;
    for (int row = 0; row < rowCount; ++row) {
        minAfter = std::max(minAfter, frameSetCellMinimum(control, row * (int)columns.size() + index, true));
        if (index > 0)
            minBefore = std::max(minBefore, frameSetCellMinimum(control, row * (int)columns.size() + index - 1, true));
    }
    const int border = std::max(0, (int)std::atof(GuiShared::field(*control, "borderWidth", "4").c_str()));
    const int lower = index > 0 ? columns[(size_t)index - 1] + minBefore + border : 0;
    const int upper = index + 1 < (int)columns.size()
        ? columns[(size_t)index + 1] - minAfter - border
        : (int)control->extentX - minAfter;
    if (offset < lower || offset > upper) return false;
    columns[(size_t)index] = offset;
    storeFrameSetOffsets(control, "columns", columns);
    layoutFrameSet(control);
    return true;
}

bool GuiRenderer::setFrameSetRowOffset(GuiControl* control, int index, int offset) {
    if (!control || control->className != "GuiFrameSetCtrl") return false;
    auto rows = frameSetOffsets(control, "rows");
    if (index < 0 || index >= (int)rows.size()) return false;
    const auto columns = frameSetOffsets(control, "columns");
    const int columnCount = std::max(1, (int)columns.size());
    int minBefore = 0, minAfter = 0;
    for (int column = 0; column < columnCount; ++column) {
        minAfter = std::max(minAfter, frameSetCellMinimum(control, index * columnCount + column, false));
        if (index > 0)
            minBefore = std::max(minBefore, frameSetCellMinimum(control, (index - 1) * columnCount + column, false));
    }
    const int border = std::max(0, (int)std::atof(GuiShared::field(*control, "borderWidth", "4").c_str()));
    const int lower = index > 0 ? rows[(size_t)index - 1] + minBefore + border : 0;
    const int upper = index + 1 < (int)rows.size()
        ? rows[(size_t)index + 1] - minAfter - border
        : (int)control->extentY - minAfter;
    if (offset < lower || offset > upper) return false;
    rows[(size_t)index] = offset;
    storeFrameSetOffsets(control, "rows", rows);
    layoutFrameSet(control);
    return true;
}

void GuiRenderer::layoutFrameSet(GuiControl* control) {
    if (!control || control->className != "GuiFrameSetCtrl") return;
    auto offsets = [control](const char* field, float limit) {
        std::vector<float> values;
        std::istringstream input(GuiShared::field(*control, field));
        float value;
        while (input >> value)
            if (std::isfinite(value)) values.push_back(std::clamp(value, 0.0f, limit));
        if (values.empty()) values.push_back(0.0f);
        return values;
    };
    const auto columns = offsets("columns", control->extentX);
    const auto rows = offsets("rows", control->extentY);
    const float border = std::max(0.0f, (float)std::atof(GuiShared::field(*control, "borderWidth", "4").c_str()));
    for (size_t i = 0; i < control->children.size(); ++i) {
        const size_t row = i / columns.size(), column = i % columns.size();
        if (row >= rows.size()) break;
        GuiControl* child = control->children[i];
        if (!child) continue;
        const float left = columns[column], top = rows[row];
        const bool hasNextColumn = column + 1 < columns.size();
        const bool hasNextRow = row + 1 < rows.size();
        const float right = hasNextColumn ? columns[column + 1] : control->extentX;
        const float bottom = hasNextRow ? rows[row + 1] : control->extentY;
        child->posX = left;
        child->posY = top;
        child->extentX = std::max(0.0f, right - left - (hasNextColumn ? border : 0.0f));
        child->extentY = std::max(0.0f, bottom - top - (hasNextRow ? border : 0.0f));
        if (ScriptObject* object = child->scriptObject()) {
            object->fields["position"] = VMValue(std::to_string((int)child->posX) + " " +
                                                  std::to_string((int)child->posY));
            object->fields["extent"] = VMValue(std::to_string((int)child->extentX) + " " +
                                                std::to_string((int)child->extentY));
        }
    }
}

GuiControl* GuiRenderer::findControl(const std::string& handle) {
    // Script handles may be SimObject ids; controls are keyed by name.
    const std::string name = ScriptEngine::instance().nameOrId(handle);
    {
        auto& reg = createdControls();
        auto it = reg.find(controlKey(handle));
        if (it != reg.end()) return it->second;
        // A script object's control is registered under its id; another
        // object's control that shares its name is not it.
        if (ScriptObject* object = ScriptEngine::instance().findObject(handle.c_str());
            object && !object->name.empty()) {
            const std::string objectKey = ScriptEngine::instance().objectKey(object);
            for (const auto& [key, ctl] : reg)
                if (ctl && key != objectKey && strcasecmp(ctl->name.c_str(), object->name.c_str()) == 0)
                    return nullptr;
        }
    }
    // Pushed dialogs are roots of the dialog stack, NOT children of the
    // canvas — search them first, otherwise every TS method call
    // (setVisible, setValue, ...) would miss the real control and act on a
    // freshly created ghost instead. NOTE: findChild only scans CHILDREN,
    // so each stack root must be matched by its own name as well.
    for (auto* d : dialogStack) {
        if (!d) continue;
        if (d->name == name) return d;
        if (GuiControl* r = d->findChild(name)) return r;
    }
    auto lit = lastPushed.find(name);
    if (lit != lastPushed.end() && lit->second)
        return lit->second;
    if (!canvas) return nullptr;
    return canvas->findChild(name);
}

bool GuiRenderer::removeControl(const std::string& name) {
    GuiControl* ctl = findControl(name);
    if (!ctl || ctl == canvas) return false;
    std::function<void(GuiControl*)> destroy = [&](GuiControl* current) {
        if (!current) return;
        const auto children = current->children;
        for (auto* child : children) destroy(child);
        {
            auto& reg = createdControls();
            for (auto it = reg.begin(); it != reg.end();)
                it = it->second == current ? reg.erase(it) : std::next(it);
        }
        lastPushed.erase(current->name);
        onAddCalled.erase(current->name);
        if (s_behaviorsAwake.erase(current) && current->behavior && current->behavior->awake) {
            current->behavior->awake = false;
            current->behavior->onSleep(*current);
        }
        s_behaviorsRendered.erase(current);
        if (s_mouseCaptured == current) s_mouseCaptured = nullptr;
        if (s_mouseControl == current) s_mouseControl = nullptr;
        current->terraformerPreview.destroy();
        current->aviFrameTexture.destroy();
        GuiShared::stopAvi(*current);
        delete current;
    };
    // Remove every raw pointer into the subtree before freeing it. A child can
    // be a dialog root or the saved focus target independently of its parent.
    dialogStack.erase(std::remove_if(dialogStack.begin(), dialogStack.end(),
        [&](GuiControl* entry) { return ctl->owns(entry); }), dialogStack.end());
    s_openPopups.erase(std::remove_if(s_openPopups.begin(), s_openPopups.end(),
        [&](GuiControl* entry) { return ctl->owns(entry); }), s_openPopups.end());
    for (auto it = focusBeforeDialog.begin(); it != focusBeforeDialog.end(); ) {
        if (ctl->owns(it->first) || ctl->owns(it->second))
            it = focusBeforeDialog.erase(it);
        else
            ++it;
    }
    if (ctl->parent) {
        auto& siblings = ctl->parent->children;
        siblings.erase(std::remove(siblings.begin(), siblings.end(), ctl), siblings.end());
    }
    if (focusedCtrl && ctl->owns(focusedCtrl))
        focusedCtrl = nullptr;
    if (pressedCtrl && ctl->owns(pressedCtrl)) {
        pressedCtrl = nullptr;
    }
    if (selectedList && ctl->owns(selectedList)) selectedList = nullptr;
    destroy(ctl);
    return true;
}

// GuiCanvas::updateCursorState (the shipped build): the topmost dialog
// that does not bypass it decides, the cursor on unless it hides it.
void GuiRenderer::updateCursorState() {
    for (auto it = dialogStack.rbegin(); it != dialogStack.rend(); ++it) {
        GuiControl* ctl = *it;
        if (!ctl) continue;
        auto field = [&](const char* name) {
            auto f = ctl->fields.find(name);
            return f != ctl->fields.end() && (f->second == "1" || strcasecmp(f->second.c_str(), "true") == 0);
        };
        if (field("bypassHideCursor")) continue;
        cursorOn_ = !field("hideCursor");
        return;
    }
    cursorOn_ = true;
}

// GuiCanvas::processMouseEvent / rootMouseDown .. rootRightMouseDragged for
// the engine GUI classes: the captured control gets everything, otherwise
// the control under the mouse (with enter/leave as it changes).
bool GuiRenderer::dispatchBehaviorMouse(int x, int y, bool left, bool right, uint8_t modifier) {
    // The stock command popup is modeless, but an open dropdown owns its
    // pointer clicks, including the click outside that dismisses it. Do not
    // offer these to the commander-map behavior underneath first.
    if (isDialogActive("CMContextPopupDlg")) {
        if (const auto* popup = findControl("CMContextPopup"); popup && popup->visible && popup->menuOpen) {
            s_mouseLeftDown = left;
            s_mouseRightDown = right;
            return false;
        }
    }
    GuiEvent ev;
    ev.x = x;
    ev.y = y;
    ev.modifier = modifier;
    ev.clickCount = s_lastClickCount;
    auto awake = [](GuiControl* ctl) {
        return ctl && ctl->behavior && ctl->behavior->awake && s_behaviorsAwake.count(ctl);
    };
    if (s_mouseCaptured && !awake(s_mouseCaptured)) s_mouseCaptured = nullptr;
    if (s_mouseControl && !awake(s_mouseControl)) s_mouseControl = nullptr;
    // findMouseControl.
    auto findMouseControl = [&]() {
        GuiControl* hit = hitTestTop(x, y);
        GuiControl* over = awake(hit) ? hit : nullptr;
        if (over != s_mouseControl) {
            if (s_mouseControl) s_mouseControl->behavior->onMouseLeave(*s_mouseControl, ev);
            s_mouseControl = over;
            if (over) over->behavior->onMouseEnter(*over, ev);
        }
        return over;
    };
    const bool moved = x != s_mouseLastX || y != s_mouseLastY;
    s_mouseLastX = x;
    s_mouseLastY = y;
    bool handled = false;
    auto target = [&]() -> GuiControl* { return s_mouseCaptured ? s_mouseCaptured : findMouseControl(); };
    if (moved) {
        if (GuiControl* t = target()) {
            if (s_mouseLeftDown) t->behavior->onMouseDragged(*t, ev);
            else if (s_mouseRightDown) t->behavior->onRightMouseDragged(*t, ev);
            else t->behavior->onMouseMove(*t, ev);
            handled = true;
        }
    }
    const uint32_t now = (uint32_t)(uint64_t)(Timer::now() * 1000.0); // Platform::getVirtualMilliseconds
    if (left != s_mouseLeftDown) {
        s_mouseLeftDown = left;
        if (left) {
            s_lastClickCount = s_leftMouseLast && now - s_lastMouseDownTime <= 500 ? s_lastClickCount + 1 : 1;
            s_leftMouseLast = true;
            s_lastMouseDownTime = now;
            ev.clickCount = s_lastClickCount;
            if (GuiControl* t = target()) { t->behavior->onMouseDown(*t, ev); handled = true; }
        } else if (GuiControl* t = target()) {
            t->behavior->onMouseUp(*t, ev);
            handled = true;
        }
    }
    if (right != s_mouseRightDown) {
        s_mouseRightDown = right;
        if (right) {
            s_lastClickCount = !s_leftMouseLast && now - s_lastMouseDownTime <= 50 ? s_lastClickCount + 1 : 1;
            s_leftMouseLast = false;
            s_lastMouseDownTime = now;
            ev.clickCount = s_lastClickCount;
            if (GuiControl* t = target()) { t->behavior->onRightMouseDown(*t, ev); handled = true; }
        } else if (GuiControl* t = target()) {
            t->behavior->onRightMouseUp(*t, ev);
            handled = true;
        }
    }
    return handled || s_mouseCaptured != nullptr;
}

bool GuiRenderer::contentShowsWorld() const {
    if (dialogStack.empty()) return true;
    std::function<bool(const GuiControl*)> has = [&](const GuiControl* ctl) {
        if (!ctl || !ctl->visible) return false;
        if (ctl->className == "GuiCommanderMap" || ctl->className == "GuiCommanderTV") return false;
        if (ctl->className == "GameTSCtrl" || EngineClasses::isA(ctl->className, "GuiTSCtrl")) return true;
        for (const auto* child : ctl->children)
            if (has(child)) return true;
        return false;
    };
    return has(dialogStack.front());
}

bool GuiRenderer::commanderTvAttached() {
    if (dialogStack.empty() || dialogStack.front()->name != "CommanderMapGui") return false;
    const GuiControl* tv = findControl("CommanderTV");
    if (!tv || !tv->visible || tv->extentX <= 0 || tv->extentY <= 0) return false;
    const ScriptObject* object = tv->scriptObject();
    if (!object) return false;
    const auto attached = object->fields.find("attached");
    const auto target = object->fields.find("target");
    return attached != object->fields.end() && attached->second.toBool() &&
           target != object->fields.end() && target->second.toInt() >= 32 &&
           target->second.toInt() < 512;
}

void GuiRenderer::captureCommanderTv(bool ready) {
    commanderTvReady_ = false;
    if (!ready) return;
    auto* tv = findControl("CommanderTV");
    if (!tv) return;
    auto& renderer = Engine::instance().renderer();
    renderer.flushSpriteBatch();
    GLint viewport[4], activeUnit, oldTexture;
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[2] <= 0 || viewport[3] <= 0) return;
    // Center-crop to the television's aspect ratio rather than stretching
    // the frame. This also works with HiDPI drawables and window resize.
    const float aspect = tv->extentX / tv->extentY;
    const int width = std::clamp((int)(viewport[3] * aspect), 1, viewport[2]);
    const int height = std::clamp((int)(viewport[2] / aspect), 1, viewport[3]);
    const int x = viewport[0] + (viewport[2] - width) / 2;
    const int y = viewport[1] + (viewport[3] - height) / 2;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &activeUnit);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture);
    if (!commanderTvFeed_.id) glGenTextures(1, &commanderTvFeed_.id);
    glBindTexture(GL_TEXTURE_2D, commanderTvFeed_.id);
    if (commanderTvFeed_.width != width || commanderTvFeed_.height != height) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, width, height, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        commanderTvFeed_.width = width;
        commanderTvFeed_.height = height;
    }
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, x, y, width, height);
    glBindTexture(GL_TEXTURE_2D, (GLuint)oldTexture);
    glActiveTexture((GLenum)activeUnit);
    commanderTvReady_ = true;
}
