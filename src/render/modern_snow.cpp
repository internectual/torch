#include "render/modern_snow.h"
#include "render/renderer.h"
#include "render/gl_wrap.h"
#include "render/weather_exposure.h"
#include "core/console.h"
#include <algorithm>
#include <cmath>

namespace ModernSnow {
namespace {
constexpr float pi = 3.14159265359f;
struct CrystalVertex { Point3F position, axis; float plate; };
struct Resources {
    Shader shader;
    GLuint vao = 0, geometry = 0, instances = 0;
    GLsizei vertices = 0;
    bool attempted = false;
    Shader contactShader;
    GLuint contactVao=0, contactGeometry=0, contactInstances=0;
    bool contactAttempted=false;
} resources;
struct Contact { Point3F position, normal; float time, seed; bool water; };
std::vector<Contact> contacts;

constexpr const char* contactVertex = R"GLSL(
#version 330 core
layout(location=0) in vec2 corner;
layout(location=1) in vec4 centerTime;
layout(location=2) in vec4 normalSeed;
uniform mat4 uView,uProjection;
uniform vec3 uCamera;
uniform float uTime,uSize;
out vec2 uv;
out vec3 world;
flat out vec3 normal;
flat out float age, seed, water, fade;
void main() {
    normal=normalize(normalSeed.xyz);
    seed=fract(abs(normalSeed.w));
    water=normalSeed.w<0.0 ? 1.0 : 0.0;
    age=max(0.0,uTime-centerTime.w);
    float melt=water>0.5 ? 0.22 : 1.35;
    melt*=mix(0.65,1.21,seed);
    float spread=smoothstep(0.0,0.45,age/melt);
    float radius=uSize*mix(0.28,1.0,spread)*(0.82+0.12*cos(seed*90.0));
    vec3 tangent=normalize(cross(abs(normal.y)<0.9 ? vec3(0,1,0) : vec3(0,0,1),normal));
    vec3 bitangent=cross(normal,tangent);
    vec3 p=centerTime.xyz+normal*0.012+radius*(tangent*corner.x+bitangent*corner.y);
    world=p;
    uv=corner;
    fade=1.0-smoothstep(40.0,80.0,length(p-uCamera));
    gl_Position=uProjection*uView*vec4(p,1);
}
)GLSL";
constexpr const char* contactFragment = R"GLSL(
#version 330 core
in vec2 uv;
in vec3 world;
flat in vec3 normal;
flat in float age,seed,water,fade;
uniform vec3 uSunDirection,uSunColor,uAmbient,uCamera;
uniform float uFilm;
out vec4 color;
void main() {
    float melt=(water>0.5 ? 0.22 : 1.35)*mix(0.65,1.21,seed);
    float thaw=smoothstep(0.0,melt+2.0,age);
    float dry=smoothstep(melt*0.66+2.0,melt+7.0,age);
    float radius=length(uv);
    float rim=1.0-smoothstep(0.60,1.0,radius);
    float alpha;
    if(uFilm>0.5) {
        alpha=0.17*rim*smoothstep(0.06,0.55,age/(melt+2.0))*(1.0-dry)*fade;
        vec3 halfDir=normalize(uSunDirection+normalize(uCamera-world)+vec3(0.0001));
        color=vec4(vec3(0.58,0.73,0.86)+uSunColor*0.15*pow(max(dot(normal,halfDir),0.0),24.0),alpha);
    } else {
        float angle=atan(uv.y,uv.x);
        float arms=0.60+0.24*cos(6.0*angle+seed*32.0)+0.10*cos(12.0*angle);
        alpha=(1.0-smoothstep(arms-0.14,arms,radius))*(1.0-thaw)*fade;
        vec3 light=uAmbient*0.5+uSunColor*(0.35+0.5*max(dot(normal,uSunDirection),0.0));
        color=vec4(vec3(0.86,0.93,1.0)*light,alpha);
    }
    if(color.a<0.003) discard;
}
)GLSL";

constexpr const char* vertex = R"GLSL(
#version 330 core
layout(location=0) in vec3 position;
layout(location=1) in vec3 axis;
layout(location=2) in float plate;
layout(location=3) in vec4 instance;
uniform mat4 uView, uProjection;
uniform vec3 uCamera;
uniform vec2 uSize;
uniform float uTime;
uniform sampler2D uExposure;
uniform bool uHasExposure;
uniform vec3 uExposureCenter;
out vec3 world, plateAxis;
out float alpha, rime;
mat3 rotation(float a, float b, float c) {
    vec3 s=sin(vec3(a,b,c)), t=cos(vec3(a,b,c));
    return mat3(t.y,0,-s.y, 0,1,0, s.y,0,t.y) *
           mat3(1,0,0, 0,t.x,s.x, 0,-s.x,t.x) *
           mat3(t.z,s.z,0, -s.z,t.z,0, 0,0,1);
}
void main() {
    float seed=instance.w;
    float count=seed<0.2 ? 1.0 : seed<0.5 ? 2.0 : 3.0;
    float phase=seed*147.31 + uTime*(0.53+seed*0.47);
    mat3 turn=rotation(phase*0.71, phase*0.43+seed*9.0, phase);
    float scale=mix(0.69,1.34,fract(seed*37.17));
    vec3 p=turn*position;
    p*=vec3(uSize.x,uSize.y,uSize.x)*scale;
    world=instance.xyz+p;
    world.xz+=0.07*vec2(sin(phase+instance.y*0.08), cos(phase*0.81+instance.y*0.07));
    plateAxis=normalize(turn*axis);
    float dist=length(world-uCamera);
    alpha=(1.0-smoothstep(45.0,75.0,dist))*smoothstep(0.12,0.55,dist);
    if(uHasExposure) {
        vec2 uv=(instance.xz-uExposureCenter.xz)/352.0+0.5;
        if(all(greaterThanEqual(uv,vec2(0))) && all(lessThanEqual(uv,vec2(1)))) {
            float roof=texture(uExposure,uv).r;
            alpha*=smoothstep(roof-0.08,roof+0.08,instance.y);
        }
    }
    rime=fract(seed*19.37);
    gl_Position=plate<count ? uProjection*uView*vec4(world,1) : vec4(2,2,2,1);
}
)GLSL";
constexpr const char* fragment = R"GLSL(
#version 330 core
in vec3 world, plateAxis;
in float alpha, rime;
uniform vec3 uCamera, uSunDirection, uSunColor, uAmbient;
uniform vec4 uTint;
out vec4 color;
void main() {
    if (alpha < 0.01) discard;
    vec3 facet=normalize(cross(dFdx(world),dFdy(world)));
    vec3 eye=normalize(uCamera-world);
    if(dot(facet,eye)<0.0) facet=-facet;
    vec3 halfDir=normalize(uSunDirection+eye+vec3(0.00001));
    float sunlight=dot(facet,uSunDirection);
    float backlit=pow(max(0.0,-dot(uSunDirection,eye)),3.0);
    vec3 diffuse=uAmbient*vec3(0.83,1.02,1.33)*0.31831*(1.15+0.52*facet.y)
       +uSunColor*(0.38+0.58*max(0.0,sunlight)+0.30*abs(sunlight)+0.42*backlit);
    diffuse*=mix(vec3(0.68,0.81,0.97),vec3(1.06),rime);
    float broad=pow(abs(dot(normalize(plateAxis),halfDir)),38.0);
    float sharp=pow(max(0.0,dot(facet,halfDir)),76.0);
    float sheen=pow(max(0.0,reflect(-eye,facet).y),9.0);
    vec3 glint=uSunColor*(1.9*broad+(8.5-3.0*rime)*sharp)
       +uAmbient*vec3(0.70,0.98,1.38)*0.31831*(1.8*sheen);
    color=vec4(uTint.rgb*diffuse+glint,alpha*uTint.a);
}
)GLSL";

bool initialize() {
    auto& r=resources;
    if (r.attempted) return r.vao != 0;
    r.attempted=true;
    if (!r.shader.load(vertex,fragment)) return false;
    std::vector<CrystalVertex> mesh;
    // Three intersecting, double-crowned plates with six notched arms.
    for (int plate=0;plate<3;++plate) {
        const float a=plate==0?0.12f:plate==1?1.08f:-0.48f;
        const float b=plate==0?0.16f:plate==1?-0.48f:1.17f;
        const Point3F u{std::cos(b),0,-std::sin(b)};
        const Point3F v{std::sin(a)*std::sin(b),std::cos(a),std::sin(a)*std::cos(b)};
        const Point3F n{std::cos(a)*std::sin(b),-std::sin(a),std::cos(a)*std::cos(b)};
        const Point3F center=plate==0?Point3F{-0.13f,0.03f,0}:plate==1?Point3F{0.25f,-0.1f,0.08f}:Point3F{-0.14f,0.17f,-0.14f};
        const float radius=plate==0?0.93f:plate==1?0.76f:0.59f;
        auto point=[&](float x,float y,float z) {
            return CrystalVertex{{center.x+radius*(u.x*x+v.x*y)+n.x*z,
                                  center.y+radius*(u.y*x+v.y*y)+n.y*z,
                                  center.z+radius*(u.z*x+v.z*y)+n.z*z},n,(float)plate};
        };
        auto top=point(0.06f,-0.08f,0.20f), bottom=point(-0.03f,0.08f,-0.18f);
        auto rim=[&](int i) {
            const float angle=2*pi*(i%24)/24;
            constexpr float outline[]={1,0.69f,0.55f,0.71f};
            float reach=outline[i%4]*(0.94f+0.06f*std::cos(3*angle));
            return point(reach*std::cos(angle),reach*std::sin(angle),0.03f*std::sin(2*angle));
        };
        for(int i=0;i<24;++i) {
            auto p=rim(i), q=rim((i+1)%24);
            mesh.insert(mesh.end(),{top,p,q,bottom,q,p});
        }
    }
    GLint oldVao=0, oldBuffer=0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer);
    glGenVertexArrays(1,&r.vao); glGenBuffers(1,&r.geometry); glGenBuffers(1,&r.instances);
    glBindVertexArray(r.vao); glBindBuffer(GL_ARRAY_BUFFER,r.geometry);
    glBufferData(GL_ARRAY_BUFFER,mesh.size()*sizeof(CrystalVertex),mesh.data(),GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(CrystalVertex),(void*)offsetof(CrystalVertex,position));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1,3,GL_FLOAT,GL_FALSE,sizeof(CrystalVertex),(void*)offsetof(CrystalVertex,axis));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2,1,GL_FLOAT,GL_FALSE,sizeof(CrystalVertex),(void*)offsetof(CrystalVertex,plate));
    glBindBuffer(GL_ARRAY_BUFFER,r.instances);
    glEnableVertexAttribArray(3); glVertexAttribPointer(3,4,GL_FLOAT,GL_FALSE,sizeof(Point4F),nullptr);
    glVertexAttribDivisor(3,1);
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer);
    r.vertices=(GLsizei)mesh.size();
    if (r.vao) Console::instance().printf(LogLevel::Info, "Modern snow: initialized 3D crystal geometry");
    return r.vao != 0;
}
bool initializeContacts() {
    auto& r=resources;
    if(r.contactAttempted) return r.contactVao!=0;
    r.contactAttempted=true;
    if(!r.contactShader.load(contactVertex,contactFragment)) return false;
    constexpr float corners[]={-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
    GLint vao=0,buffer=0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao); glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&buffer);
    glGenVertexArrays(1,&r.contactVao); glGenBuffers(1,&r.contactGeometry); glGenBuffers(1,&r.contactInstances);
    glBindVertexArray(r.contactVao); glBindBuffer(GL_ARRAY_BUFFER,r.contactGeometry);
    glBufferData(GL_ARRAY_BUFFER,sizeof(corners),corners,GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,0,nullptr);
    glBindBuffer(GL_ARRAY_BUFFER,r.contactInstances);
    for(GLuint i=1;i<=2;++i) {
        glEnableVertexAttribArray(i); glVertexAttribPointer(i,4,GL_FLOAT,GL_FALSE,8*sizeof(float),(void*)((i-1)*4*sizeof(float)));
        glVertexAttribDivisor(i,1);
    }
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    return r.contactVao!=0;
}
}

bool render(const std::vector<Point4F>& flakes, const MatrixF& view, const MatrixF& projection,
            Point3F camera, Point2F size, ColorF tint, Point3F sunDirection,
            Point3F sunColor, Point3F ambient, float time) {
    if (flakes.empty()) return true;
    if (!initialize()) return false;
    auto& r=resources;
    GLint program=0,vao=0,buffer=0,srcRGB=0,dstRGB=0,srcA=0,dstA=0,active=0,texture=0;
    GLboolean depth=GL_TRUE;
    const bool blend=glIsEnabled(GL_BLEND), cull=glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CURRENT_PROGRAM,&program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&buffer); glGetBooleanv(GL_DEPTH_WRITEMASK,&depth);
    glGetIntegerv(GL_BLEND_SRC_RGB,&srcRGB); glGetIntegerv(GL_BLEND_DST_RGB,&dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcA); glGetIntegerv(GL_BLEND_DST_ALPHA,&dstA);
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active); glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    r.shader.bind();
    r.shader.setUniform("uView",view); r.shader.setUniform("uProjection",projection);
    r.shader.setUniform("uCamera",camera); r.shader.setUniform("uSize",size);
    r.shader.setUniform("uTint",tint); r.shader.setUniform("uSunDirection",sunDirection);
    r.shader.setUniform("uSunColor",sunColor); r.shader.setUniform("uAmbient",ambient);
    r.shader.setUniform("uTime",time);
    WeatherExposure::bind(r.shader);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
    glBindVertexArray(r.vao); glBindBuffer(GL_ARRAY_BUFFER,r.instances);
    glBufferData(GL_ARRAY_BUFFER,flakes.size()*sizeof(Point4F),flakes.data(),GL_STREAM_DRAW);
    glDrawArraysInstanced(GL_TRIANGLES,0,r.vertices,(GLsizei)flakes.size());
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glUseProgram(program); glDepthMask(depth);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,texture); glActiveTexture(active);
    glBlendFuncSeparate(srcRGB,dstRGB,srcA,dstA);
    if (!blend) glDisable(GL_BLEND);
    if (cull) glEnable(GL_CULL_FACE);
    return true;
}
void release() {
    auto& r=resources;
    if (r.vao) glDeleteVertexArrays(1,&r.vao);
    if (r.geometry) glDeleteBuffers(1,&r.geometry);
    if (r.instances) glDeleteBuffers(1,&r.instances);
    r.vao=r.geometry=r.instances=0; r.vertices=0; r.attempted=false;
    r.shader.destroy();
    if(r.contactVao) glDeleteVertexArrays(1,&r.contactVao);
    if(r.contactGeometry) glDeleteBuffers(1,&r.contactGeometry);
    if(r.contactInstances) glDeleteBuffers(1,&r.contactInstances);
    r.contactVao=r.contactGeometry=r.contactInstances=0; r.contactAttempted=false;
    r.contactShader.destroy();
    contacts.clear();
}
void clearContacts() { contacts.clear(); }
void addContact(Point3F position, Point3F normal, float time, float seed, bool water) {
    if(contacts.size()>=2048) contacts.erase(contacts.begin(),contacts.begin()+256);
    contacts.push_back({position,normal,time,seed,water});
}
void renderContacts(const MatrixF& view,const MatrixF& projection,Point3F camera,
                    Point3F sunDirection,Point3F sunColor,Point3F ambient,float time,float size) {
    contacts.erase(std::remove_if(contacts.begin(),contacts.end(),[time](const Contact& c) {
        return time<c.time || time-c.time>10.0f;
    }),contacts.end());
    if(contacts.empty() || !initializeContacts()) return;
    struct Instance { Point4F centerTime,normalSeed; };
    std::vector<Instance> instances;
    instances.reserve(contacts.size());
    for(const auto& c:contacts) {
        const float dx=c.position.x-camera.x,dy=c.position.y-camera.y,dz=c.position.z-camera.z;
        if(dx*dx+dy*dy+dz*dz>80*80) continue;
        instances.push_back({{c.position.x,c.position.y,c.position.z,c.time},
                             {c.normal.x,c.normal.y,c.normal.z,c.water ? -(1.0f+c.seed) : c.seed}});
    }
    if(instances.empty()) return;
    auto& r=resources;
    GLint program=0,vao=0,buffer=0,srcRGB=0,dstRGB=0,srcA=0,dstA=0;
    GLboolean depth=GL_TRUE;
    const bool blend=glIsEnabled(GL_BLEND),cull=glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CURRENT_PROGRAM,&program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&buffer); glGetBooleanv(GL_DEPTH_WRITEMASK,&depth);
    glGetIntegerv(GL_BLEND_SRC_RGB,&srcRGB); glGetIntegerv(GL_BLEND_DST_RGB,&dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcA); glGetIntegerv(GL_BLEND_DST_ALPHA,&dstA);
    r.contactShader.bind();
    r.contactShader.setUniform("uView",view); r.contactShader.setUniform("uProjection",projection);
    r.contactShader.setUniform("uCamera",camera); r.contactShader.setUniform("uTime",time);
    r.contactShader.setUniform("uSize",size); r.contactShader.setUniform("uSunDirection",sunDirection);
    r.contactShader.setUniform("uSunColor",sunColor); r.contactShader.setUniform("uAmbient",ambient);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA); glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
    glBindVertexArray(r.contactVao); glBindBuffer(GL_ARRAY_BUFFER,r.contactInstances);
    glBufferData(GL_ARRAY_BUFFER,instances.size()*sizeof(Instance),instances.data(),GL_STREAM_DRAW);
    r.contactShader.setUniform("uFilm",1.0f); glDrawArraysInstanced(GL_TRIANGLES,0,6,(GLsizei)instances.size());
    r.contactShader.setUniform("uFilm",0.0f); glDrawArraysInstanced(GL_TRIANGLES,0,6,(GLsizei)instances.size());
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer); glUseProgram(program); glDepthMask(depth);
    glBlendFuncSeparate(srcRGB,dstRGB,srcA,dstA);
    if(!blend) glDisable(GL_BLEND);
    if(cull) glEnable(GL_CULL_FACE);
}
}
