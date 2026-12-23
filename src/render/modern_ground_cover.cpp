#include "render/modern_ground_cover.h"
#include "render/gl_wrap.h"

#include "render/renderer.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace GroundCover {

Material materialKind(std::string_view name) {
    std::string s(name);
    for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    if (s.find("snow") != s.npos || s.find("lava") != s.npos || s.find("lakebed") != s.npos ||
        s.find("ice") != s.npos) return Material::None;
    if (s.find("grass") != s.npos || s.find("moss") != s.npos || s.find("swamp") != s.npos ||
        s.find("sedge") != s.npos) return Material::Plant;
    if (s.find("rock") != s.npos || s.find("gravel") != s.npos || s.find("scree") != s.npos)
        return Material::Stone;
    return Material::None;
}

static Material profileMaterial(std::string_view paint) {
    if (paint == "darkGrass" || paint == "mixedGrass" || paint == "lightGrass" ||
        paint == "dryGrass" || paint == "mossyDirt") return Material::Plant;
    if (paint == "mossyRock" || paint == "lightRock") return Material::Stone;
    return Material::None;
}

namespace {
constexpr int parts = 36;
constexpr size_t retainedTiles = 112;
constexpr const char* coverVert = R"(
#version 330 core
layout(location=0) in float aPart;
layout(location=1) in vec4 aCenter; // xyz, rotation
layout(location=2) in vec4 aShape;  // radius, height, rock flag, wind phase
layout(location=3) in vec3 aPaint;
layout(location=4) in vec2 aRootSlope;
layout(location=5) in vec2 aRootInfo; // selected toe, exposed reach
layout(location=6) in vec2 aRootUV;
uniform mat4 uView;
uniform mat4 uProjection;
uniform vec3 uCamPos;
uniform vec2 uCoverWind;
uniform float uCoverSeconds;
out vec3 vCoverPos;
out vec3 vCoverColor;
out float vCoverHeight;
out float vCoverKind;
out vec2 vCoverUV;
vec2 turned(float a, vec2 p) {
    return vec2(cos(a)*p.x - sin(a)*p.y, sin(a)*p.x + cos(a)*p.y);
}
void main() {
    int index = int(aPart);
    float dist = length(aCenter.xyz - uCamPos);
    float fadeStart = 16.0, reach = 30.0;
    if (aShape.z < 0.5) { fadeStart = 38.0; reach = 68.0; }
    else if (aShape.z < 1.5) { fadeStart = 23.0; reach = 39.0; }
    else if (aShape.z < 2.5) { fadeStart = 22.0; reach = 36.0; }
    else if (aShape.z < 3.5) { fadeStart = 16.0; reach = 30.0; }
    else if (aShape.z < 4.5) { fadeStart = 13.0; reach = 26.0; }
    else if (aShape.z > 8.5) { fadeStart = 19.0; reach = 36.0; }
    else if (aShape.z > 7.5) { reach = aShape.w; fadeStart = reach - 5.0; }
    if (dist >= reach) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        vCoverPos = aCenter.xyz;
        vCoverColor = vec3(0.0);
        vCoverHeight = 0.0;
        vCoverKind = aShape.z;
        vCoverUV = vec2(0.0);
        return;
    }
    float fade = 1.0 - smoothstep(fadeStart, reach, dist);
    vec3 local;
    if (aShape.z > 8.5) {
        // Exposed hillside soil, short woody runs and sod on the same slope.
        int tri=index/3, corner=index%3;
        vec3 p;
        float green=clamp(aRootInfo.x,0.0,1.0);
        if(tri<4) {
            float angle=float(tri+(corner==2?1:0))*1.5707963;
            vec2 rim=vec2(cos(angle),sin(angle))*aShape.x;
            p=corner==0?vec3(0.0,aShape.y*0.65,0.0):vec3(rim.x,-0.04,rim.y);
            vCoverColor=aPaint*(corner==0?1.0:0.70+0.10*cos(angle));
        } else if(tri<8) {
            float t=corner==0?0.0:1.0;
            float side=corner==1?-1.0:corner==2?1.0:0.0;
            vec2 q=vec2((float(tri-4)*0.14-0.22)+t*aShape.x*1.7,
                        side*aShape.x*0.09+float(tri-5)*0.09);
            p=vec3(q.x,0.018+t*0.012,q.y);
            vCoverColor=aPaint*vec3(0.80,0.67,0.48);
        } else {
            float angle=float(tri-8)*1.5707963;
            vec2 axis=vec2(cos(angle),sin(angle)),side=vec2(-axis.y,axis.x);
            vec2 q=axis*aShape.x*(corner==2?0.9:0.35)+side*(corner==0?-0.018:corner==1?0.018:0.0);
            p=vec3(q.x,corner==2?aShape.y*(0.65+green*0.35):-0.025,q.y);
            vCoverColor=aPaint*mix(vec3(0.74,0.65,0.47),vec3(0.95,1.18,0.72),green);
        }
        p.xz=turned(aCenter.w,p.xz);
        p.y+=dot(aRootSlope,p.xz);
        vCoverPos=aCenter.xyz+p*fade;
        vCoverUV=vec2(0.0);vCoverHeight=0.0;vCoverKind=aShape.z;
        gl_Position=uProjection*uView*vec4(vCoverPos,1.0);
        return;
    }
    if (aShape.z > 4.5 && aShape.z < 7.5) {
        int tri=index/3, corner=index%3;
        vec3 p=vec3(0.0);
        if (aShape.z < 5.5) {
            // Fallen twigs, with a shorter fork attached to the main stem.
            bool fork=tri>=6;
            int face=tri%6, side=face/2, halfFace=face%2;
            bool end=halfFace==0 ? corner==2 : corner!=0;
            int rim=halfFace==0 ? (corner==1?side+1:side) : (corner==2?side+1:side);
            float t=float(end);
            vec2 start=fork?vec2(-0.05,0.0):vec2(-0.5,0.0);
            vec2 finish=fork?vec2(0.22,-0.24):vec2(0.5,0.12);
            vec2 axis=normalize(finish-start), crossAxis=vec2(-axis.y,axis.x);
            float angle=float(rim)*2.0943951;
            float radius=(1.0-0.65*t)*aShape.y;
            vec2 xz=mix(start,finish,t)*aShape.x+crossAxis*cos(angle)*radius;
            xz=turned(aCenter.w,xz);
            p=vec3(xz.x,0.025+sin(angle)*radius+t*0.012,xz.y);
            vCoverColor=aPaint*(0.76+0.20*max(sin(angle),0.0));
        } else if (aShape.z < 6.5) {
            // Two cupped fallen leaves, each with a raised midrib.
            int leaf=tri/6, edge=tri%6;
            float angle=aCenter.w+float(leaf)*2.25;
            vec2 axis=vec2(cos(angle),sin(angle)), side=vec2(-axis.y,axis.x);
            float theta=float(edge+(corner==2?1:0))*1.04719755;
            vec2 xz=corner==0 ? vec2(0.0) :
                axis*(cos(theta)*aShape.x*0.36)+side*(sin(theta)*aShape.x*0.17);
            xz+=axis*aShape.x*0.22;
            p=vec3(xz.x,corner==0?0.042:0.015+0.009*abs(sin(theta)),xz.y);
            vCoverColor=aPaint*(corner==0?1.12:0.78+0.14*cos(theta));
        } else {
            // Small irregular gravel clusters.
            int rock=tri/4, face=tri%4;
            float angle=aCenter.w+float(rock)*2.399963;
            vec2 center=vec2(cos(angle),sin(angle))*aShape.x*0.28;
            float rim=float(face+(corner==2?1:0))*1.5707963+angle;
            vec2 xz=center+(corner==0?vec2(0.0):vec2(cos(rim),sin(rim))*aShape.x*0.16);
            p=vec3(xz.x,corner==0?aShape.y*(0.72+0.1*float(rock)):0.0,xz.y);
            vCoverColor=aPaint*(corner==0?1.1:0.76+0.13*cos(rim));
        }
        p.y+=dot(aRootSlope,p.xz);
        vCoverPos=aCenter.xyz+p*fade;
        vCoverUV=vec2(0.0); vCoverHeight=0.0; vCoverKind=aShape.z;
        gl_Position=uProjection*uView*vec4(vCoverPos,1.0);
        return;
    } else if (aShape.z > 3.5 && aShape.z < 4.5) {
        int leaf=index/6,corner=index%6;
        float angle=aCenter.w+float(leaf)*1.04719755;
        vec2 axis=vec2(cos(angle),sin(angle)),side=vec2(-sin(angle),cos(angle));
        float along=corner==0||corner==3?0.08:(corner==1||corner==5?0.54:1.0);
        float lateral=corner==1?-0.50:(corner==5?0.50:0.0);
        vec2 p=axis*(along*aShape.x)+side*(lateral*aShape.x*0.56);
        float lift=0.02+sin(along*3.14159265)*0.12*aShape.y;
        local=vec3(p.x,lift,p.y);
        local.y+=dot(aRootSlope,local.xz);
        vCoverUV=vec2(0.0);vCoverHeight=0.0;vCoverKind=4.0;
        vCoverColor=aPaint*(0.82+0.12*cos(angle*2.0)+0.06*along);
    } else if (aShape.z > 2.5 && aShape.z < 3.5) {
        int segment=index/3,point=index%3;
        if(segment<8) {
            float t0=float(segment)/8.0,t1=float(segment+1)/8.0;
            float t=point==0?t0:t1;
            float angle=aShape.w+t*5.25;
            vec2 radial=vec2(cos(angle),sin(angle));
            vec2 side=vec2(-radial.y,radial.x);
            float width=(0.012+0.008*float(segment%3==1))*(1.0-0.38*t);
            float sideSign=point==2?-1.0:1.0;
            vec2 center=radial*aShape.x;
            local=vec3(center+side*sideSign*width,0.10+t*aShape.y);
            vCoverColor=aPaint*(0.69+0.10*sin(angle*2.0));
            vCoverUV=aRootUV+vec2(t*5.25/6.2831853*3.0,t*aShape.y/4.4);
            vCoverHeight=t;
        } else {
            int leaf=segment-8;
            float t=(float(leaf)+0.5)/4.0;
            float angle=aShape.w+t*5.25;
            vec2 radial=vec2(cos(angle),sin(angle));
            vec2 side=vec2(-radial.y,radial.x);
            float handed=(leaf%2==0)?1.0:-1.0;
            vec2 facing=normalize(radial*0.58+side*(handed*0.82));
            vec2 leafSide=vec2(-facing.y,facing.x);
            vec2 base=radial*aShape.x;
            float length=clamp(aShape.x*0.42,0.12,0.34),width=length*0.44;
            vec2 p=point==0?base:base+facing*length+leafSide*(point==1?width:-width);
            float y=0.10+t*aShape.y+(point==0?0.0:0.035);
            local=vec3(p.x,y,p.y);
            vCoverColor=aPaint*(0.94+0.09*sin(angle*3.0));
            vCoverUV=vec2(0.0);vCoverHeight=t;
        }
        vCoverKind=3.0;
        vCoverPos=aCenter.xyz+local*fade;
        gl_Position=uProjection*uView*vec4(vCoverPos,1.0);
        return;
    } else if (aShape.z > 1.5 && aShape.z < 2.5) {
        int root = index / 3;
        int point = index % 3;
        if (root != int(aRootInfo.x + 0.5)) {
            gl_Position=vec4(2.0,2.0,2.0,1.0);
            vCoverColor=vec3(0.0);vCoverHeight=0.0;vCoverKind=2.0;vCoverPos=vec3(0.0);
            return;
        }
        float angle = aCenter.w + float(root) * 0.78539816;
        vec2 axis = vec2(cos(angle), sin(angle));
        float side = point == 0 ? 0.0 : point == 1 ? -1.0 : 1.0;
        float along = point == 0 ? max(0.08,aShape.x-aRootInfo.y) : aShape.x;
        float width = point == 0 ? aShape.y * 0.65 : aShape.y * 0.08;
        vec2 rootPoint = axis * along + vec2(-axis.y, axis.x) * side * width;
        float ground = aRootSlope.x * rootPoint.x + aRootSlope.y * rootPoint.y - 0.045;
        local = vec3(rootPoint.x, point == 0 ? aShape.y * 0.55 : ground, rootPoint.y);
        vCoverColor = aPaint * (point == 0 ? 1.12 : 0.84 + 0.08 * sin(angle * 3.0));
        float trail=clamp((along-(aShape.x-aRootInfo.y))/max(aRootInfo.y,0.001),0.0,1.0);
        vCoverUV=aRootUV+vec2(side*width/(6.2831853*max(aShape.x-aRootInfo.y,0.12))*3.0,
                              trail*aRootInfo.y/4.4);
        vCoverHeight = 0.0;
    } else if (aShape.z > 0.5 && aShape.z < 1.5) {
        int side = index / 3;
        int point = index % 3;
        float angle = (float(side) + float(point == 2)) * 1.04719755 + aCenter.w;
        float irregular = 0.83 + 0.17 * sin(angle * 3.0 + aShape.w);
        vec2 base = vec2(cos(angle),sin(angle)) * aShape.x * irregular;
        local = point == 0 ? vec3(0.12*aShape.x,aShape.y,0.0)
                           : vec3(base.x,-0.045,base.y);
        vCoverColor = aPaint * (0.74 + 0.24 * max(cos(angle - 0.3), 0.0)
                              + (point == 0 ? 0.08 : 0.0));
        vCoverUV=vec2(0.0);
        vCoverHeight = 0.0;
    } else if (aShape.z > 7.5) {
        // Four crowns of three thin blades, matching the distant cover mesh.
        int blade=index/3, corner=index%3, crown=blade/3;
        float seed=aCenter.w+float(blade)*2.3999632;
        float variation=fract(sin(seed*17.13+1.7)*43758.5453);
        float azimuth=aCenter.w+float(crown)*2.4;
        vec2 crownPos=vec2(cos(azimuth),sin(azimuth))*aShape.x*(0.22+0.17*variation);
        float angle=azimuth+float(blade%3)*2.4+0.65*variation;
        vec2 axis=vec2(cos(angle),sin(angle)), side=vec2(-axis.y,axis.x);
        float tip=float(corner==2), scale=aShape.x/0.48;
        float height=aShape.y*(0.58+0.55*variation);
        float width=0.014*scale*(0.65+0.75*variation);
        vec2 p=crownPos+axis*(tip*height*(0.22+1.04*variation))+
            side*(corner==0?-width:corner==1?width:0.0);
        if(corner==2) p+=uCoverWind*(0.025+0.035*sin(uCoverSeconds*1.75+aCenter.w+float(blade)));
        local=vec3(p.x,-0.025+tip*height*(0.78+0.16*variation),p.y);
        local.y+=dot(aRootSlope,local.xz);
        vCoverHeight=tip;
        vCoverColor=aPaint*mix(vec3(0.74,0.77,0.63),
            mix(vec3(1.78,1.96,1.37),vec3(2.85,2.17,1.24),pow(variation,3.0)*0.9),tip);
        vCoverUV=vec2(0.0);
    } else {
        int blade = index / 6;
        int corner = index % 6;
        float side = (corner == 0 || corner == 3 || corner == 5) ? -1.0 : 1.0;
        bool top = corner == 2 || corner == 4 || corner == 5;
        float h = float(top);
        float angle = aCenter.w + float(blade) * 1.04719755;
        vec2 p = turned(angle, vec2(side * (top ? 0.032 : 0.16) * aShape.x,
                 (top ? 0.49 : 0.18) * aShape.x));
        float phase = aShape.z > 7.5 ? aCenter.w : aShape.w;
        if (top) p += uCoverWind * (0.08 + 0.10 * sin(uCoverSeconds * 1.75 + phase));
        local = vec3(p.x, h * aShape.y * (0.76 + 0.12 * float(blade)), p.y);
        if (aShape.z > 7.5) local.y += dot(aRootSlope, local.xz);
        vCoverHeight = h;
        vCoverColor = aPaint * (0.70 + 0.14 * float(blade) + 0.27 * h);
        vCoverUV=vec2(0.0);
    }
    vCoverKind = aShape.z;
    vCoverPos = aCenter.xyz + local * fade;
    gl_Position = uProjection * uView * vec4(vCoverPos, 1.0);
}
)";
constexpr const char* coverFrag = R"(
#version 330 core
in vec3 vCoverPos;
in vec3 vCoverColor;
in float vCoverHeight;
in float vCoverKind;
in vec2 vCoverUV;
uniform vec3 uCamPos;
uniform sampler2D uBarkTexture;
uniform int uUseBarkTexture;
uniform vec3 uCoverFogColor;
uniform vec2 uCoverFogRange;
uniform vec4 uCoverFog0;
uniform vec4 uCoverFog1;
uniform vec4 uCoverFog2;
out vec4 FragColor;
void main() {
    vec3 color = vCoverColor;
    if(uUseBarkTexture!=0&&vCoverKind>1.5&&vCoverKind<2.5) {
        vec4 bark=texture(uBarkTexture,vCoverUV);
        if(bark.a<0.08)discard;
        color*=bark.rgb;
    }
    if (vCoverKind < 0.5) color *= mix(vec3(0.78, 0.84, 0.67), vec3(1.10,1.04,0.86), vCoverHeight);
    if (uCoverFogRange.y > uCoverFogRange.x) {
        float dist = length(vCoverPos - uCamPos);
        if (dist >= uCoverFogRange.y) discard;
        float t = 1.0 - clamp((dist-uCoverFogRange.x)/(uCoverFogRange.y-uCoverFogRange.x), 0.0, 1.0);
        float haze = 1.0 - t*t;
        vec4 layers[3] = vec4[3](uCoverFog0, uCoverFog1, uCoverFog2);
        float lo = min(vCoverPos.y,uCamPos.y), hi = max(vCoverPos.y,uCamPos.y);
        float vol = 0.0;
        for (int i=0; i<3; ++i) {
            vec4 f=layers[i];
            float part = hi-lo > 0.01 ? max(0.0,min(hi,f.z)-max(lo,f.y))/(hi-lo)
                      : float(lo>=f.y && lo<=f.z);
            vol += dist * f.x * f.w * part;
        }
        color = mix(color, uCoverFogColor, clamp(vol+haze,0.0,1.0));
    }
    FragColor = vec4(clamp(color,0.0,1.0),1.0);
}
)";

struct Instance {
    std::array<float,4> center, shape;
    std::array<float,3> paint;
    std::array<float,2> rootSlope{};
    std::array<float,2> rootInfo{};
    std::array<float,2> rootUV{};
};
struct Tile {
    struct BarkBatch {
        GLuint vao=0,buffer=0;
        GLsizei count=0;
        uint32_t texture=0;
        std::vector<Instance> instances, visible;
    };
    GLuint vao = 0, buffer = 0;
    GLsizei count = 0;
    std::vector<Instance> instances, visible;
    std::vector<BarkBatch> bark;
    uint64_t frame = 0;
    bool nearBandsBuilt = false;
    void release() {
        if (vao) glDeleteVertexArrays(1, &vao);
        if (buffer) glDeleteBuffers(1, &buffer);
        for(auto& batch:bark) {
            if(batch.vao)glDeleteVertexArrays(1,&batch.vao);
            if(batch.buffer)glDeleteBuffers(1,&batch.buffer);
        }
        bark.clear();
    }
};

float volumeWeight(const TerrainBlock& terrain, size_t index, size_t slot) {
    const auto& weights = slot < 4 ? terrain.splatPixels0 : terrain.splatPixels1;
    const size_t at = index * 4 + slot % 4;
    return at < weights.size() ? weights[at] / 255.0f : 0.0f;
}

struct SplatSample {
    size_t a,b,c,d;
    float fx,fz;
    float weight(const TerrainBlock& terrain,size_t slot) const {
        const float top=volumeWeight(terrain,a,slot)*(1.0f-fx)+volumeWeight(terrain,b,slot)*fx;
        const float bottom=volumeWeight(terrain,c,slot)*(1.0f-fx)+volumeWeight(terrain,d,slot)*fx;
        return top*(1.0f-fz)+bottom*fz;
    }
};

SplatSample sampleSplat(const TerrainBlock& terrain,float x,float z) {
    const float gx=(x-terrain.worldOffset.x)/terrain.squareSize;
    const float gz=(terrain.worldOffset.z-z)/terrain.squareSize;
    const int ix=(int)std::floor(gx),iz=(int)std::floor(gz);
    const auto wrap=[&](int n){return (n%terrain.size+terrain.size)%terrain.size;};
    const size_t left=wrap(ix),right=wrap(ix+1),top=(size_t)wrap(iz)*terrain.size,
                 bottom=(size_t)wrap(iz+1)*terrain.size;
    return {top+left,top+right,bottom+left,bottom+right,gx-std::floor(gx),gz-std::floor(gz)};
}

uint64_t key(int x, int z) { return (uint64_t(uint32_t(x)) << 32) | uint32_t(z); }
float smoothRange(float low,float high,float value) {
    const float t=std::clamp((value-low)/(high-low),0.0f,1.0f);
    return t*t*(3.0f-2.0f*t);
}
} // namespace

struct Pass::Impl {
    explicit Impl(uint32_t key) : seed(key) {}
    Shader shader;
    GLuint partsBuffer = 0;
    uint32_t seed;
    uint64_t frame = 0;
    uint64_t rootSignature = std::numeric_limits<uint64_t>::max();
    bool triedShader = false;
    std::unordered_map<uint64_t,Tile> tiles;
};

Pass::Pass(uint32_t seed) : impl(std::make_unique<Impl>(seed)) {}
Pass::~Pass() {
    if (!SDL_GL_GetCurrentContext()) { impl->shader.id = 0; return; }
    for (auto& [_, t] : impl->tiles) t.release();
    if (impl->partsBuffer) glDeleteBuffers(1, &impl->partsBuffer);
}

void Pass::draw(Renderer& renderer, TerrainBlock& terrain, Point3F camera,
                Point3F sun, ColorF ambient, ColorF sunlight, bool fog,
                ColorF fogColor, float fogStart, float fogEnd, const ColorF (&volumes)[3],
                Point2F wind, float seconds, const std::vector<TreeRoot>& treeRoots,
                const std::vector<BankZone>& swampBanks,
                const Exclusion& excluded) {
    if (!terrain.loaded || terrain.size < 2 || !(terrain.squareSize > 0.0f) ||
        !std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z) ||
        std::fabs(camera.x) > 1e5f || std::fabs(camera.z) > 1e5f) return;
    auto& state = *impl;
    uint64_t rootSignature=1469598103934665603ull;
    auto mixSignature=[&](uint64_t value){rootSignature=(rootSignature^value)*1099511628211ull;};
    auto mixFloat=[&](float value){mixSignature(std::hash<float>{}(value));};
    mixSignature((uint64_t)(uint32_t)terrain.size);
    mixFloat(terrain.squareSize);mixFloat(terrain.worldOffset.x);mixFloat(terrain.worldOffset.z);
    for(size_t i=0;i<terrain.textureNames.size()&&i<6;++i) {
        mixSignature(std::hash<std::string>{}(terrain.textureNames[i]));
        if(i<terrain.detailTerrainPaints.size())
            mixSignature(std::hash<std::string>{}(terrain.detailTerrainPaints[i]));
    }
    mixSignature(treeRoots.size());
    for(const auto& root:treeRoots) {
        mixFloat(root.x);mixFloat(root.z);mixFloat(root.radius);
        mixFloat(root.stemRadius);
        mixSignature(root.barkTexture);
        for(const auto& uv:root.barkUV){mixFloat(uv.x);mixFloat(uv.y);}
        for(float extent:root.contour)mixFloat(extent);
    }
    mixSignature(swampBanks.size());
    for(const auto& bank:swampBanks) {
        mixFloat(bank.x);mixFloat(bank.z);mixFloat(bank.sizeX);mixFloat(bank.sizeZ);mixFloat(bank.level);
    }
    if(state.rootSignature!=rootSignature) {
        for(auto& [_,tile]:state.tiles)tile.release();
        state.tiles.clear();
        state.rootSignature=rootSignature;
    }
    if (!state.triedShader) {
        state.triedShader = true;
        if (state.shader.load(coverVert, coverFrag)) {
            float corners[parts];
            for (int i = 0; i < parts; ++i) corners[i] = (float)i;
            glGenBuffers(1, &state.partsBuffer);
            glBindBuffer(GL_ARRAY_BUFFER, state.partsBuffer);
            glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
        }
    }
    if (!state.shader.loaded || !state.partsBuffer) return;
    const GLboolean cull = glIsEnabled(GL_CULL_FACE);
    const GLboolean blend = glIsEnabled(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    auto& shader = state.shader;
    shader.bind();
    shader.setUniform("uProjection", renderer.projection);
    shader.setUniform("uView", renderer.view);
    shader.setUniform("uCamPos", camera);
    shader.setUniform("uCoverWind", wind);
    shader.setUniform("uCoverSeconds", seconds);
    shader.setUniform("uCoverFogColor", Point3F{fogColor.r,fogColor.g,fogColor.b});
    shader.setUniform("uCoverFogRange", fog ? Point2F{fogStart,fogEnd} : Point2F{0,0});
    shader.setUniform("uCoverFog0", volumes[0]);shader.setUniform("uCoverFog1", volumes[1]);shader.setUniform("uCoverFog2",volumes[2]);
    std::array<Material,6> materials{};
    for (size_t i = 0; i < terrain.textureNames.size() && i < materials.size(); ++i) {
        materials[i] = materialKind(terrain.textureNames[i]);
        if (i < terrain.detailTerrainPaints.size() && !terrain.detailTerrainPaints[i].empty())
            materials[i] = profileMaterial(terrain.detailTerrainPaints[i]);
    }
    const int minX=(int)std::floor((camera.x-drawRadius)/tileSpan), maxX=(int)std::floor((camera.x+drawRadius)/tileSpan);
    const int minZ=(int)std::floor((camera.z-drawRadius)/tileSpan), maxZ=(int)std::floor((camera.z+drawRadius)/tileSpan);
    ++state.frame;
    for (int tz=minZ;tz<=maxZ;++tz) for (int tx=minX;tx<=maxX;++tx) {
        const float x0=tx*tileSpan,z0=tz*tileSpan;
        const float dx=camera.x-std::clamp(camera.x,x0,x0+tileSpan);
        const float dz=camera.z-std::clamp(camera.z,z0,z0+tileSpan);
        if (dx*dx+dz*dz>drawRadius*drawRadius) continue;
        auto [it, isNew] = state.tiles.try_emplace(key(tx,tz));
        auto& tile = it->second;
        const bool nearBands=dx*dx+dz*dz<36.0f*36.0f;
        if(!isNew && nearBands && !tile.nearBandsBuilt) {
            tile.release();
            tile=Tile{};
            isNew=true;
        }
        tile.frame = state.frame;
        if (isNew) {
            tile.nearBandsBuilt=nearBands;
            uint32_t random = tileSeed(state.seed, tx, tz);
            std::vector<Instance> instances;
            std::map<uint32_t,std::vector<Instance>> barkInstances;
            instances.reserve(samplesPerAxis*samplesPerAxis);
            for (int j=0;j<samplesPerAxis;++j) for (int i=0;i<samplesPerAxis;++i) {
                // Consume the entire sample before filtering so all future
                // placements are independent of exclusions and render order.
                const Patch seed = candidate(random,tx,tz,i,j);
                if (!terrain.contains(seed.x,seed.z) || terrain.isEmptySquare(seed.x,seed.z)) continue;
                const auto splat=sampleSplat(terrain,seed.x,seed.z);
                float grass=0.0f,rock=0.0f,plantHeight=0.0f;
                for (size_t m=0;m<materials.size();++m) {
                    const float weight=splat.weight(terrain,m);
                    if (materials[m]==Material::Plant) {
                        const float height = m < terrain.detailGrassHeights.size() &&
                            terrain.detailGrassHeights[m] >= 0.0f ? terrain.detailGrassHeights[m] : 1.0f;
                        grass += weight;
                        plantHeight += weight * height;
                    }
                    if (materials[m]==Material::Stone) rock+=weight;
                }
                const bool plant=grass>=0.22f && seed.pick<std::min(0.9f,grass*1.25f);
                const bool stone=!plant && rock>=0.4f && seed.pick>0.80f;
                if (!plant && !stone) continue;
                const float h=terrain.sampleHeight(seed.x,seed.z);
                const float grassHeight = grass > 0.0f ? std::clamp(plantHeight / grass, 0.0f, 1.0f) : 1.0f;
                const float gx=terrain.sampleHeight(seed.x+0.8f,seed.z)-terrain.sampleHeight(seed.x-0.8f,seed.z);
                const float gz=terrain.sampleHeight(seed.x,seed.z+0.8f)-terrain.sampleHeight(seed.x,seed.z-0.8f);
                if (std::hypot(gx,gz)>(plant?1.22f:0.92f) || excluded({seed.x,h,seed.z})) continue;
                const Point3F tint=terrain.sampleBounceTint(seed.x,seed.z);
                const float baked=terrain.sampleLightmapNdotL(seed.x,seed.z);
                const float sunAmount=baked>=0 ? baked : std::max(0.0f,sun.y);
                const float variation=0.81f+0.36f*seed.color;
                auto light=[&](float ground,float hue,float a,float s){
                    return std::min(1.0f,(0.67f*ground+0.33f*hue)*std::clamp(a+s*sunAmount,0.22f,1.0f)*variation);
                };
                constexpr Point3F blades{0.24f,0.32f,0.105f}, stones{0.35f,0.34f,0.31f};
                const Point3F hue = plant ? blades : stones;
                instances.push_back({{seed.x,h-0.025f,seed.z,seed.angle},
                    {plant?0.23f+0.39f*seed.scale:0.24f+0.34f*seed.scale,
                     plant?(0.24f+0.55f*seed.scale)*grassHeight:0.12f+0.19f*seed.scale,
                     stone?1.0f:0.0f,seed.color*6.2831853f},
                    {light(tint.x,hue.x,ambient.r,sunlight.r),light(tint.y,hue.y,ambient.g,sunlight.g),
                     light(tint.z,hue.z,ambient.b,sunlight.b)}, {0.0f,0.0f}});
            }
            // MapGenius uses a second, coarser grass band with a stable rank
            // per clump. Its cutoff fades over five metres and reaches 88 m.
            constexpr int coverGrid=13;
            constexpr float coverCell=16.0f;
            for(int cz=0;cz<2;++cz) for(int cx=0;cx<2;++cx) {
                const int cellX=tx*2+cx, cellZ=tz*2+cz;
                uint32_t coverRandom=tileSeed(state.seed ^ 0x43a6d219u,cellX,cellZ);
                uint32_t rankRandom=tileSeed(state.seed ^ 0x9274f31bu,cellX,cellZ);
                for(int j=0;j<coverGrid;++j) for(int i=0;i<coverGrid;++i) {
                    const float x=(cellX+(i+random01(coverRandom))/coverGrid)*coverCell;
                    const float z=(cellZ+(j+random01(coverRandom))/coverGrid)*coverCell;
                    const float density=random01(coverRandom), jitter=random01(coverRandom);
                    const float angle=random01(coverRandom)*6.2831853f, tint=random01(coverRandom);
                    const float cutoff=coverCutoff(random01(rankRandom));
                    if(!terrain.contains(x,z)||terrain.isEmptySquare(x,z))continue;
                    const auto splat=sampleSplat(terrain,x,z);
                    float grass=0.0f,grassHeight=0.0f;
                    for(size_t m=0;m<materials.size();++m) if(materials[m]==Material::Plant) {
                        const float weight=splat.weight(terrain,m);
                        grass+=weight;
                        grassHeight+=weight*(m<terrain.detailGrassHeights.size() &&
                            terrain.detailGrassHeights[m]>=0.0f ? terrain.detailGrassHeights[m] : 1.0f);
                    }
                    const float patch=0.5f+0.25f*std::sin(x*0.39f+z*0.21f)+0.25f*std::sin(z*0.61f-x*0.13f);
                    if(density>=grass*(0.68f+0.32f*patch))continue;
                    const float h=terrain.sampleHeight(x,z);
                    const float gx=(terrain.sampleHeight(x+0.8f,z)-terrain.sampleHeight(x-0.8f,z))/1.6f;
                    const float gz=(terrain.sampleHeight(x,z+0.8f)-terrain.sampleHeight(x,z-0.8f))/1.6f;
                    const float up=1.0f/std::sqrt(1.0f+gx*gx+gz*gz);
                    if(density>std::max(0.0f,(up-0.47f)*3.6f)||excluded({x,h,z}))continue;
                    const Point3F ground=terrain.sampleBounceTint(x,z);
                    const float baked=terrain.sampleLightmapNdotL(x,z);
                    const float sunAmount=baked>=0?baked:std::max(0.0f,sun.y);
                    const float value=0.94f+0.36f*tint;
                    auto light=[&](float g,float a,float s){return g*value*std::clamp(a+s*sunAmount,0.22f,1.0f);};
                    const float scale=(0.71f+0.51f*jitter)*(0.82f+0.3f*patch);
                    const float height=grass>0.0f?std::clamp(grassHeight/grass,0.0f,1.0f):1.0f;
                    instances.push_back({{x,h-0.025f,z,angle},{0.48f*scale,0.40f*scale*height,8.0f,cutoff},
                        {light(ground.x,ambient.r,sunlight.r),light(ground.y,ambient.g,sunlight.g),
                         light(ground.z,ambient.b,sunlight.b)},{gx,gz}});
                }
            }
            if(nearBands) {
            // Broadleaf plants occupy the broken sward between meadow and
            // mossy soil. Use the same patch and slope weighting as MapGenius.
            constexpr int leafGrid=11;
            constexpr float leafCell=8.0f;
            for(int cz=0;cz<4;++cz) for(int cx=0;cx<4;++cx) {
                const int cellX=tx*4+cx,cellZ=tz*4+cz;
                uint32_t leafRandom=tileSeed(state.seed ^ 0x56b4e831u,cellX,cellZ);
                for(int j=0;j<leafGrid;++j) for(int i=0;i<leafGrid;++i) {
                    const float x=(cellX+(i+random01(leafRandom))/leafGrid)*leafCell;
                    const float z=(cellZ+(j+random01(leafRandom))/leafGrid)*leafCell;
                    const float density=random01(leafRandom),jitter=random01(leafRandom);
                    const float angle=random01(leafRandom)*6.2831853f,tint=random01(leafRandom);
                    if(!terrain.contains(x,z)||terrain.isEmptySquare(x,z))continue;
                    const auto splat=sampleSplat(terrain,x,z);
                    float meadow=0.0f,soil=0.0f,sand=0.0f;
                    for(size_t m=0;m<terrain.textureNames.size() && m<6;++m) {
                        const std::string_view paint=m<terrain.detailTerrainPaints.size()?terrain.detailTerrainPaints[m]:std::string_view{};
                        const float w=splat.weight(terrain,m);
                        if(paint=="darkGrass"||paint=="mixedGrass"||paint=="lightGrass"||paint=="dryGrass") meadow+=w;
                        else if(paint=="mossyDirt") soil+=w;
                        else if(paint=="burntSand") sand+=w;
                        else if(paint.empty() && materials[m]==Material::Plant) meadow+=w;
                    }
                    if(meadow+soil<=0.0f)continue;
                    const float h=terrain.sampleHeight(x,z);
                    const float gx=(terrain.sampleHeight(x+0.8f,z)-terrain.sampleHeight(x-0.8f,z))/1.6f;
                    const float gz=(terrain.sampleHeight(x,z+0.8f)-terrain.sampleHeight(x,z-0.8f))/1.6f;
                    const float up=1.0f/std::sqrt(1.0f+gx*gx+gz*gz);
                    const Point3F ground=terrain.sampleBounceTint(x,z);
                    const float green=std::clamp(0.45f+(ground.y-ground.x)/
                        (ground.x+ground.y+0.008f)*1.65f,0.0f,1.0f);
                    const float edge=4.0f*soil*meadow;
                    const float habitat=std::clamp(meadow*(0.08f+0.62f*green)*(1.0f-0.7f*sand)+
                        soil*(0.025f+0.58f*green*green)+edge*0.54f,0.0f,1.0f)*
                        (0.12f+0.88f*smoothRange(0.62f,0.92f,up));
                    const float patch=0.5f+0.25f*std::sin(x*0.39f+z*0.21f)+
                        0.25f*std::sin(z*0.61f-x*0.13f);
                    const float cover=smoothRange(0.32f,0.78f,patch+0.13f*std::sin(x*1.12f-z*0.73f));
                    if(density>=habitat*cover || density>std::max(0.0f,(up-0.47f)*3.6f) || excluded({x,h,z}))continue;
                    const float baked=terrain.sampleLightmapNdotL(x,z);
                    const float sunAmount=baked>=0?baked:std::max(0.0f,sun.y);
                    const float scale=(0.53f+0.9f*jitter)*(0.82f+0.3f*patch);
                    const float luma=0.2126f*ground.x+0.7152f*ground.y+0.0722f*ground.z;
                    auto light=[&](float g,float pigment,float a,float s){
                        return (0.24f*g+0.76f*luma*pigment)*(0.87f+0.44f*tint)*
                            std::clamp(a+s*sunAmount,0.22f,1.0f);
                    };
                    instances.push_back({{x,h-0.025f,z,angle},{0.84f*scale,0.55f*scale,4.0f,0.0f},
                        {light(ground.x,0.68f+0.27f*tint,ambient.r,sunlight.r),
                         light(ground.y,2.08f,ambient.g,sunlight.g),
                         light(ground.z,0.65f+0.29f*(1.0f-tint),ambient.b,sunlight.b)},{gx,gz}});
                }
            }
            // Hillside sod and exposed soil follow the fall line. The same
            // paint and slope weights control their density as in MapGenius.
            constexpr int bankGrid=9;
            constexpr float bankCell=8.0f;
            for(int cz=0;cz<4;++cz) for(int cx=0;cx<4;++cx) {
                const int cellX=tx*4+cx,cellZ=tz*4+cz;
                uint32_t bankRandom=tileSeed(state.seed ^ 0x72d904abu,cellX,cellZ);
                for(int j=0;j<bankGrid;++j) for(int i=0;i<bankGrid;++i) {
                    const float x=(cellX+(i+random01(bankRandom))/bankGrid)*bankCell;
                    const float z=(cellZ+(j+random01(bankRandom))/bankGrid)*bankCell;
                    const float density=random01(bankRandom),jitter=random01(bankRandom);
                    const float rotation=random01(bankRandom),tint=random01(bankRandom);
                    if(!terrain.contains(x,z)||terrain.isEmptySquare(x,z))continue;
                    const float h=terrain.sampleHeight(x,z);
                    const float gx=(terrain.sampleHeight(x+0.8f,z)-terrain.sampleHeight(x-0.8f,z))/1.6f;
                    const float gz=(terrain.sampleHeight(x,z+0.8f)-terrain.sampleHeight(x,z-0.8f))/1.6f;
                    const float up=1.0f/std::sqrt(1.0f+gx*gx+gz*gz);
                    const float slopeCover=smoothRange(0.134f,0.357f,1.0f-up)/std::max(up,0.36f);
                    if(density>=slopeCover)continue;
                    const auto splat=sampleSplat(terrain,x,z);
                    float soil=0.0f,rock=0.0f;
                    for(size_t m=0;m<terrain.textureNames.size() && m<6;++m) {
                        const std::string_view paint=m<terrain.detailTerrainPaints.size()?terrain.detailTerrainPaints[m]:std::string_view{};
                        const float w=splat.weight(terrain,m);
                        if(profileMaterial(paint)==Material::Plant || (paint.empty() && materials[m]==Material::Plant))soil+=w;
                        else if(!paint.empty() || materials[m]==Material::Stone)rock+=w;
                    }
                    const Point3F ground=terrain.sampleBounceTint(x,z);
                    const float green=std::clamp(0.45f+(ground.y-ground.x)/
                        (ground.x+ground.y+0.008f)*1.65f,0.0f,1.0f);
                    const float bank=std::clamp(soil+0.38f*rock*smoothRange(0.48f,0.82f,green),0.0f,1.0f);
                    const float patch=0.5f+0.25f*std::sin(x*0.39f+z*0.21f)+
                        0.25f*std::sin(z*0.61f-x*0.13f);
                    if(density>=bank*slopeCover*(0.22f+0.78f*smoothRange(0.22f,0.78f,patch))||excluded({x,h,z}))continue;
                    const float baked=terrain.sampleLightmapNdotL(x,z);
                    const float sunAmount=baked>=0?baked:std::max(0.0f,sun.y);
                    const float scale=(0.53f+0.9f*jitter)*(0.82f+0.3f*patch);
                    const float angle=std::atan2(-gz,-gx)+(rotation-0.5f)*0.92f;
                    auto light=[&](float g,float a,float s){return g*(0.87f+0.44f*tint)*std::clamp(a+s*sunAmount,0.22f,1.0f);};
                    instances.push_back({{x,h-0.025f,z,angle},{0.38f*scale,0.23f*scale,9.0f,rotation},
                        {light(ground.x,ambient.r,sunlight.r),light(ground.y,ambient.g,sunlight.g),
                         light(ground.z,ambient.b,sunlight.b)},{gx,gz},{green,0.0f}});
                }
            }
            }
            // A separate seed stream keeps litter independent of grass and
            // tree placement as material profiles change.
            uint32_t litterRandom=tileSeed(state.seed ^ 0xb5297a4du,tx,tz);
            for(int j=0;j<samplesPerAxis;++j) for(int i=0;i<samplesPerAxis;++i) {
                const Patch seed=candidate(litterRandom,tx,tz,i,j);
                if(!terrain.contains(seed.x,seed.z)||terrain.isEmptySquare(seed.x,seed.z)) continue;
                const auto splat=sampleSplat(terrain,seed.x,seed.z);
                float green=0.0f, mineral=0.0f, soil=0.0f;
                for(size_t m=0;m<materials.size() && m<terrain.textureNames.size();++m) {
                    const float weight=splat.weight(terrain,m);
                    if(materials[m]==Material::Plant) green+=weight;
                    else if(materials[m]==Material::Stone) mineral+=weight;
                    else if(m<terrain.detailTerrainPaints.size()) {
                        const auto& paint=terrain.detailTerrainPaints[m];
                        if(paint=="burntSand") soil+=weight;
                    }
                }
                const float chance=std::clamp(0.32f*green+0.40f*mineral+0.26f*soil,0.0f,0.5f);
                if(seed.pick>=chance) continue;
                const float h=terrain.sampleHeight(seed.x,seed.z);
                const float gx=(terrain.sampleHeight(seed.x+0.8f,seed.z)-terrain.sampleHeight(seed.x-0.8f,seed.z))/1.6f;
                const float gz=(terrain.sampleHeight(seed.x,seed.z+0.8f)-terrain.sampleHeight(seed.x,seed.z-0.8f))/1.6f;
                if(std::hypot(gx,gz)>0.55f || excluded({seed.x,h,seed.z})) continue;
                const int kind=mineral+soil>green ? 7 : seed.color<0.47f ? 5 : 6;
                const Point3F hue=kind==5 ? Point3F{0.25f,0.17f,0.085f} :
                    kind==6 ? Point3F{0.32f,0.23f,0.10f} : Point3F{0.33f,0.31f,0.27f};
                const Point3F tint=terrain.sampleBounceTint(seed.x,seed.z);
                const float baked=terrain.sampleLightmapNdotL(seed.x,seed.z);
                const float sunAmount=baked>=0 ? baked : std::max(0.0f,sun.y);
                auto light=[&](float ground,float pigment,float a,float s) {
                    return (0.35f*ground+0.65f*pigment)*std::clamp(a+s*sunAmount,0.22f,1.0f)*
                           (0.80f+0.35f*seed.scale);
                };
                instances.push_back({{seed.x,h+0.008f,seed.z,seed.angle},
                    {kind==5 ? 0.42f+0.42f*seed.scale : 0.24f+0.32f*seed.scale,
                     kind==5 ? 0.018f : 0.06f+0.055f*seed.scale,(float)kind,0.0f},
                    {light(tint.x,hue.x,ambient.r,sunlight.r),light(tint.y,hue.y,ambient.g,sunlight.g),
                     light(tint.z,hue.z,ambient.b,sunlight.b)}, {gx,gz}});
            }
            for (const auto& root : treeRoots) {
                const float radius = std::clamp(root.radius, 1.2f, 4.8f);
                if (root.x < x0 || root.x >= x0 + tileSpan ||
                    root.z < z0 || root.z >= z0 + tileSpan ||
                    !terrain.contains(root.x, root.z)) continue;
                uint32_t rootRandom=tileSeed(state.seed^(uint32_t)std::lround(root.x*8.0f),
                    (int)std::lround(root.z*8.0f),0x7f4a7c15);
                const float y = terrain.sampleHeight(root.x, root.z);
                if (excluded({root.x, y, root.z})) continue;
                const Point3F tint = terrain.sampleBounceTint(root.x, root.z);
                const float baked = terrain.sampleLightmapNdotL(root.x, root.z);
                const float sunAmount = baked >= 0 ? baked : std::max(0.0f, sun.y);
                auto rootLight = [&](float ground, float hue, float a, float s) {
                    return std::min(1.0f, (0.67f * ground + 0.33f * hue) *
                        std::clamp(a + s * sunAmount, 0.22f, 1.0f));
                };
                const float angle = root.x * 0.03f + root.z * 0.017f;
                const auto rootHeight=[&](float x,float z){return terrain.contains(x,z)?terrain.sampleHeight(x,z):y;};
                for(int toe=0;toe<8;++toe) {
                    const float contour=root.contour[(size_t)toe]>0.05f
                        ? std::min(root.contour[(size_t)toe],radius):radius*0.72f;
                    const float reach=0.48f+0.52f*random01(rootRandom);
                    const float length=contour+reach;
                    const float direction=angle+toe*0.78539816f;
                    const float ux=std::cos(direction),uz=std::sin(direction);
                    bool supported=true;
                    for(int sample=1;sample<=5;++sample) {
                        const float distance=contour+reach*(sample/5.0f);
                        const float x=root.x+ux*distance,z=root.z+uz*distance;
                        if(!terrain.contains(x,z)||terrain.isEmptySquare(x,z)) {supported=false;break;}
                        const float h=terrain.sampleHeight(x,z);
                        if(excluded({x,h,z})) {supported=false;break;}
                    }
                    if(!supported)continue;
                    const float slope=(rootHeight(root.x+ux*length,root.z+uz*length)-
                                       rootHeight(root.x-ux*length,root.z-uz*length))/(2.0f*length);
                    const float crossSlope=(rootHeight(root.x-uz*length,root.z+ux*length)-
                                            rootHeight(root.x+uz*length,root.z-ux*length))/(2.0f*length);
                    auto& destination=root.barkTexture?barkInstances[root.barkTexture]:instances;
                    destination.push_back({{root.x,y-0.015f,root.z,angle},
                        {length,0.15f+0.4f*std::min(reach,1.12f),2.0f,0.0f},
                        {rootLight(tint.x,0.30f,ambient.r,sunlight.r),
                         rootLight(tint.y,0.21f,ambient.g,sunlight.g),
                         rootLight(tint.z,0.12f,ambient.b,sunlight.b)},
                        {slope,crossSlope},{(float)toe,reach},
                        {root.barkUV[(size_t)toe].x,root.barkUV[(size_t)toe].y}});
                }
                const float vinePhase=random01(rootRandom)*6.2831853f;
                auto& vineDestination=root.barkTexture?barkInstances[root.barkTexture]:instances;
                vineDestination.push_back({{root.x,y-0.015f,root.z,vinePhase},
                    {std::clamp(root.stemRadius,0.16f,0.85f),1.12f+1.4f*random01(rootRandom),3.0f,vinePhase},
                    {rootLight(tint.x,0.20f,ambient.r,sunlight.r),
                     rootLight(tint.y,0.31f,ambient.g,sunlight.g),
                     rootLight(tint.z,0.16f,ambient.b,sunlight.b)},
                    {0.0f,0.0f},{0.0f,0.0f},
                    {root.barkUV[0].x,root.barkUV[0].y}});
            }
            // Declared treeGround sites receive a small stable understory
            // patch around their measured trunk footprints, even where the
            // surrounding terrain paint is sparse.
            for (const auto& root : treeRoots) {
                const float radius=std::clamp(root.radius,0.55f,4.8f);
                if(root.x<x0-radius-1.5f||root.x>x0+tileSpan+radius+1.5f||
                   root.z<z0-radius-1.5f||root.z>z0+tileSpan+radius+1.5f)continue;
                uint32_t random=tileSeed(state.seed ^ mixBits((uint32_t)std::lround(root.x*8.0f)),
                                         (int)std::lround(root.z*8.0f),0x6d2b79f5);
                const int patches=std::clamp((int)std::lround(6.2831853f*radius/2.8f),4,13);
                const float phase=random01(random);
                for(int patch=0;patch<patches;++patch) {
                    const float angle=6.2831853f*(patch+phase+(random01(random)-0.5f)*0.38f)/patches;
                    const float distance=radius+0.48f+0.52f*random01(random);
                    const float bx=root.x+std::cos(angle)*distance;
                    const float bz=root.z+std::sin(angle)*distance;
                    const float lateralX=-std::sin(angle),lateralZ=std::cos(angle);
                    const int shoots=2+(random01(random)>0.5f)+(random01(random)>0.5f);
                    for(int plant=0;plant<shoots;++plant) {
                        const float x=bx+lateralX*(random01(random)-0.5f)*0.85f+
                            std::cos(angle)*(random01(random)*0.5f);
                        const float z=bz+lateralZ*(random01(random)-0.5f)*0.85f+
                            std::sin(angle)*(random01(random)*0.5f);
                        if(x<x0||x>=x0+tileSpan||z<z0||z>=z0+tileSpan)continue;
                        if(!terrain.contains(x,z)||terrain.isEmptySquare(x,z))continue;
                        const float h=terrain.sampleHeight(x,z);
                        const float gx=terrain.sampleHeight(x+0.7f,z)-terrain.sampleHeight(x-0.7f,z);
                        const float gz=terrain.sampleHeight(x,z+0.7f)-terrain.sampleHeight(x,z-0.7f);
                        if(std::hypot(gx,gz)>1.4f||excluded({x,h,z}))continue;
                        const Point3F tint=terrain.sampleBounceTint(x,z);
                        const float baked=terrain.sampleLightmapNdotL(x,z);
                        const float sunAmount=baked>=0?baked:std::max(0.0f,sun.y);
                        const float variation=0.82f+0.32f*random01(random);
                        auto shade=[&](float ground,float hue,float a,float s){
                            return std::min(1.0f,(0.67f*ground+0.33f*hue)*
                                std::clamp(a+s*sunAmount,0.22f,1.0f)*variation);
                        };
                        const float scale=0.55f+0.45f*random01(random);
                        instances.push_back({{x,h-0.02f,z,angle},
                            {0.20f+0.18f*scale,0.53f+0.40f*scale,0.0f,random01(random)*6.2831853f},
                            {shade(tint.x,0.19f,ambient.r,sunlight.r),
                             shade(tint.y,0.27f,ambient.g,sunlight.g),
                             shade(tint.z,0.12f,ambient.b,sunlight.b)}, {0.0f,0.0f}});
                    }
                }
            }
            for(size_t bankIndex=0;bankIndex<swampBanks.size();++bankIndex) {
                const auto& bank=swampBanks[bankIndex];
                const float bankX=bank.x+2048.0f*std::round((camera.x-(bank.x+bank.sizeX*0.5f))/2048.0f);
                const float bankZ=bank.z+2048.0f*std::round((camera.z-(bank.z+bank.sizeZ*0.5f))/2048.0f);
                uint32_t random=tileSeed(state.seed^mixBits((uint32_t)bankIndex+0x6d2b79f5u),tx,tz);
                for(int row=0;row<samplesPerAxis;++row)for(int column=0;column<samplesPerAxis;++column) {
                    const Patch seed=candidate(random,tx,tz,column,row);
                    if(seed.x<bankX||seed.x>=bankX+bank.sizeX||seed.z<bankZ||seed.z>=bankZ+bank.sizeZ||
                       !terrain.contains(seed.x,seed.z)||terrain.isEmptySquare(seed.x,seed.z))continue;
                    const float h=terrain.sampleHeight(seed.x,seed.z),depth=bank.level-h;
                    if(depth< -0.43f||depth>1.05f)continue;
                    const float gx=terrain.sampleHeight(seed.x+0.7f,seed.z)-terrain.sampleHeight(seed.x-0.7f,seed.z);
                    const float gz=terrain.sampleHeight(seed.x,seed.z+0.7f)-terrain.sampleHeight(seed.x,seed.z-0.7f);
                    const float grade=std::clamp(std::hypot(gx,gz)/1.4f,0.12f,1.6f);
                    const float shoreDistance=depth/grade;
                    if(std::fabs(shoreDistance)>3.6f||excluded({seed.x,bank.level+1.0f,seed.z}))continue;
                    const float pocket=0.5f+0.26f*std::sin(1.18f*seed.x+0.61f*seed.z+1.7f*std::sin(seed.z*0.41f))+
                        0.24f*std::sin(0.79f*seed.z-0.5f*seed.x);
                    const float shelter=0.5f+0.28f*std::sin(0.29f*seed.x-0.18f*seed.z+1.4f*std::sin(0.13f*seed.z))+
                        0.22f*std::sin(0.34f*seed.z+0.16f*seed.x);
                    enum class BankPlant { Splaying, Rush, Budding, Broadleaf, None };
                    BankPlant kind=BankPlant::None;
                    if(seed.color<0.19f)continue; // swampDeposit supplies the peat and ground litter.
                    if(seed.color<0.58f) {
                        const float edge=smoothRange(0.01f,0.11f,depth)*
                            (1.0f-smoothRange(0.55f,1.05f,depth))*
                            (1.0f-smoothRange(0.35f,0.8f+1.48f*pocket,shoreDistance));
                        const float stand=smoothRange(0.24f,0.66f,0.64f*pocket+0.36f*shelter);
                        if(seed.pick<edge*(0.18f+0.82f*stand))kind=BankPlant::Broadleaf;
                        else continue;
                    } else {
                        const float shore=smoothRange(-0.04f,0.12f,depth)*
                            (1.0f-smoothRange(0.48f,0.85f,depth))*
                            (1.0f-smoothRange(1.1f,2.6f+pocket,shoreDistance));
                        const float stand=smoothRange(0.31f,0.69f,0.53f*pocket+0.47f*shelter);
                        if(seed.pick>=shore*(0.055f+0.85f*stand))continue;
                        kind=seed.color<0.78f?BankPlant::Splaying:
                             seed.color<0.934f?BankPlant::Rush:BankPlant::Budding;
                    }
                    if(kind==BankPlant::None)continue;
                    const Point3F tint=terrain.sampleBounceTint(seed.x,seed.z);
                    const float baked=terrain.sampleLightmapNdotL(seed.x,seed.z);
                    const float sunAmount=baked>=0?baked:std::max(0.0f,sun.y);
                    const float variation=0.82f+0.32f*seed.scale;
                    auto shade=[&](float ground,float hue,float a,float s){
                        return std::min(1.0f,(0.67f*ground+0.33f*hue)*
                            std::clamp(a+s*sunAmount,0.22f,1.0f)*variation);
                    };
                    float spread,height,base,plantKind;
                    Point3F hue;
                    if(kind==BankPlant::Broadleaf) {
                        spread=0.98f+0.86f*seed.scale;
                        height=0.51f+0.18f*seed.scale;
                        base=bank.level-0.012f;plantKind=4.0f;
                        hue={0.255f,0.36f,0.16f};
                    } else {
                        spread=0.64f+0.54f*seed.scale;
                        if(kind==BankPlant::Splaying)spread*=1.16f;
                        height=std::max(0.0f,depth)+0.12f+0.33f*seed.scale*seed.scale+
                            (kind==BankPlant::Budding?0.095f:0.0f);
                        base=h-0.025f;plantKind=0.0f;
                        hue=kind==BankPlant::Budding?Point3F{0.31f,0.34f,0.19f}:Point3F{0.25f,0.31f,0.15f};
                    }
                    instances.push_back({{seed.x,base,seed.z,seed.angle},
                        {spread,height,plantKind,seed.angle},
                        {shade(tint.x,hue.x,ambient.r,sunlight.r),
                         shade(tint.y,hue.y,ambient.g,sunlight.g),
                         shade(tint.z,hue.z,ambient.b,sunlight.b)}, {0.0f,0.0f}});
                }
            }
            auto uploadInstances=[&](const std::vector<Instance>& source,GLuint& vao,GLuint& buffer,GLsizei& count,
                                     std::vector<Instance>& retained) {
                if(source.empty())return;
                retained=source;
                glGenVertexArrays(1,&vao);glGenBuffers(1,&buffer);
                glBindVertexArray(vao);
                glBindBuffer(GL_ARRAY_BUFFER,state.partsBuffer);
                glVertexAttribPointer(0,1,GL_FLOAT,GL_FALSE,sizeof(float),nullptr);
                glEnableVertexAttribArray(0);
                glBindBuffer(GL_ARRAY_BUFFER,buffer);
                glBufferData(GL_ARRAY_BUFFER,source.size()*sizeof(Instance),source.data(),GL_DYNAMIC_DRAW);
                glVertexAttribPointer(1,4,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,center));
                glVertexAttribPointer(2,4,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,shape));
                glVertexAttribPointer(3,3,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,paint));
                glVertexAttribPointer(4,2,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,rootSlope));
                glVertexAttribPointer(5,2,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,rootInfo));
                glVertexAttribPointer(6,2,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,rootUV));
                for(GLuint a=1;a<=6;++a){glEnableVertexAttribArray(a);glVertexAttribDivisor(a,1);}
                count=(GLsizei)source.size();
            };
            uploadInstances(instances,tile.vao,tile.buffer,tile.count,tile.instances);
            for(auto& [texture,source]:barkInstances) {
                Tile::BarkBatch batch;batch.texture=texture;
                uploadInstances(source,batch.vao,batch.buffer,batch.count,batch.instances);
                tile.bark.push_back(batch);
            }
        }
        auto compactVisible=[&](const std::vector<Instance>& source,std::vector<Instance>& visible,
                                GLuint buffer,GLsizei& visibleCount) {
            visible.clear();
            for(const auto& instance:source) {
                const int kind=(int)std::lround(instance.shape[2]);
                const float dx=instance.center[0]-camera.x;
                const float dy=instance.center[1]-camera.y;
                const float dz=instance.center[2]-camera.z;
                if(withinLodRange(kind,dx,dy,dz,instance.shape[3])) visible.push_back(instance);
            }
            visibleCount=(GLsizei)visible.size();
            if(!visible.empty()) {
                glBindBuffer(GL_ARRAY_BUFFER,buffer);
                glBufferData(GL_ARRAY_BUFFER,visible.size()*sizeof(Instance),visible.data(),GL_STREAM_DRAW);
            }
        };
        shader.setUniform("uUseBarkTexture",(int32_t)0);
        GLsizei visibleCount=0;
        compactVisible(tile.instances,tile.visible,tile.buffer,visibleCount);
        if (visibleCount) {
            glBindVertexArray(tile.vao);
            glDrawArraysInstanced(GL_TRIANGLES,0,parts,visibleCount);
        }
        for(auto& batch:tile.bark) {
            GLsizei barkVisibleCount=0;
            compactVisible(batch.instances,batch.visible,batch.buffer,barkVisibleCount);
            if(!barkVisibleCount)continue;
            glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,batch.texture);
            shader.setUniform("uBarkTexture",(int32_t)0);
            shader.setUniform("uUseBarkTexture",(int32_t)1);
            glBindVertexArray(batch.vao);
            glDrawArraysInstanced(GL_TRIANGLES,0,parts,barkVisibleCount);
        }
    }
    shader.setUniform("uUseBarkTexture",(int32_t)0);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER,0);
    if (cull) glEnable(GL_CULL_FACE);
    if (blend) glEnable(GL_BLEND);
    while (state.tiles.size()>retainedTiles) {
        const auto oldest=std::min_element(state.tiles.begin(),state.tiles.end(),
            [](const auto& a,const auto& b){return a.second.frame<b.second.frame;});
        oldest->second.release();
        state.tiles.erase(oldest);
    }
}
} // namespace GroundCover
