#include "render/weather_exposure.h"
#include "game/collision.h"
#include "render/renderer.h"
#include "render/gl_wrap.h"
#include "core/console.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace WeatherExposure {
namespace {
constexpr float half=176.0f;
Shader shader;
GLuint texture=0,fb=0,depth=0,vao=0,buffer=0;
Point3F center{};
const CollisionTri* previous=nullptr;
size_t previousCount=0;
bool ready=false,attempted=false;
constexpr const char* vertex=R"GLSL(
#version 330 core
layout(location=0) in vec3 position;
uniform vec3 uCenter;
out float height;
void main() {
    vec3 p=position-uCenter;
    height=position.y;
    gl_Position=vec4(p.x/176.0,p.z/176.0,-p.y/384.0,1);
}
)GLSL";
constexpr const char* fragment=R"GLSL(
#version 330 core
in float height;
layout(location=0) out float surfaceHeight;
void main() { surfaceHeight=height; }
)GLSL";
bool initialize() {
    if(attempted) return texture && fb && vao;
    attempted=true;
    if(!shader.load(vertex,fragment)) return false;
    glGenTextures(1,&texture); glBindTexture(GL_TEXTURE_2D,texture);
    glTexImage2D(GL_TEXTURE_2D,0,GL_R32F,512,512,0,GL_RED,GL_FLOAT,nullptr);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1,&fb); glGenRenderbuffers(1,&depth);
    glBindRenderbuffer(GL_RENDERBUFFER,depth); glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH_COMPONENT24,512,512);
    glBindFramebuffer(GL_FRAMEBUFFER,fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,texture,0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,depth);
    if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE) return false;
    glGenVertexArrays(1,&vao); glGenBuffers(1,&buffer);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(Point3F),nullptr);
    if(vao) Console::instance().printf(LogLevel::Info,"Modern weather: initialized shelter map");
    return vao!=0;
}
}
void update(const CollisionMesh& collision,Point3F camera) {
    if(!collision.loaded || collision.triangles.empty()) { ready=false; return; }
    const Point3F next{std::floor(camera.x/16.0f)*16.0f,std::floor(camera.y/32.0f)*32.0f,
                       std::floor(camera.z/16.0f)*16.0f};
    if(ready && next.x==center.x && next.y==center.y && next.z==center.z &&
       previous==collision.triangles.data() && previousCount==collision.triangles.size()) return;
    GLint oldFb=0,rb=0,viewport[4],program=0,oldVao=0,oldBuffer=0,active=0,binding=0,depthFunc=GL_LESS;
    GLboolean mask=GL_TRUE;
    const bool depthTest=glIsEnabled(GL_DEPTH_TEST),cull=glIsEnabled(GL_CULL_FACE);
    const bool blend=glIsEnabled(GL_BLEND),scissor=glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING,&oldFb); glGetIntegerv(GL_RENDERBUFFER_BINDING,&rb);
    glGetIntegerv(GL_VIEWPORT,viewport); glGetIntegerv(GL_CURRENT_PROGRAM,&program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao); glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active); glGetIntegerv(GL_DEPTH_FUNC,&depthFunc);
    glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D,&binding); glGetBooleanv(GL_DEPTH_WRITEMASK,&mask);
    bool ok=initialize();
    if(ok) {
        std::vector<Point3F> vertices;
        for(const auto& tri:collision.triangles) {
            if(tri.forceField) continue;
            const auto& a=tri.v0; const auto& b=tri.v1; const auto& c=tri.v2;
            if(std::min({a.x,b.x,c.x})>next.x+half || std::max({a.x,b.x,c.x})<next.x-half ||
               std::min({a.z,b.z,c.z})>next.z+half || std::max({a.z,b.z,c.z})<next.z-half) continue;
            vertices.insert(vertices.end(),{a,b,c});
        }
        glBindFramebuffer(GL_FRAMEBUFFER,fb); glViewport(0,0,512,512);
        glDisable(GL_CULL_FACE); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
        glEnable(GL_DEPTH_TEST); glDepthMask(GL_TRUE); glDepthFunc(GL_LESS);
        const GLfloat clearHeight[4]={-100000,0,0,0}; glClearBufferfv(GL_COLOR,0,clearHeight);
        glClear(GL_DEPTH_BUFFER_BIT);
        shader.bind(); shader.setUniform("uCenter",next);
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
        glBufferData(GL_ARRAY_BUFFER,vertices.size()*sizeof(Point3F),vertices.data(),GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES,0,(GLsizei)vertices.size());
        center=next; previous=collision.triangles.data(); previousCount=collision.triangles.size();
    }
    glBindFramebuffer(GL_FRAMEBUFFER,oldFb); glBindRenderbuffer(GL_RENDERBUFFER,rb);
    glViewport(viewport[0],viewport[1],viewport[2],viewport[3]); glUseProgram(program);
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer);
    glBindTexture(GL_TEXTURE_2D,binding); glActiveTexture(active);
    glDepthMask(mask); glDepthFunc(depthFunc);
    if(!depthTest) glDisable(GL_DEPTH_TEST);
    if(cull) glEnable(GL_CULL_FACE);
    if(blend) glEnable(GL_BLEND);
    if(scissor) glEnable(GL_SCISSOR_TEST);
    ready=ok;
}
void bind(Shader& target) {
    target.setUniform("uHasExposure",(int32_t)ready);
    if(!ready) return;
    GLint active=0; glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,texture); glActiveTexture(active);
    target.setUniform("uExposure",(int32_t)0);
    target.setUniform("uExposureCenter",center);
}
void bindSurface(Shader& target) {
    target.setUniform("uRainExposure", (int32_t)16);
    target.setUniform("uRainExposureEnabled", (int32_t)ready);
    if (!ready) return;
    GLint active=0; glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    glActiveTexture(GL_TEXTURE0 + 16); glBindTexture(GL_TEXTURE_2D,texture); glActiveTexture(active);
    target.setUniform("uRainExposureCenter",center);
}
void invalidate() { ready=false; previous=nullptr; previousCount=0; }
void release() {
    if(texture) glDeleteTextures(1,&texture);
    if(fb) glDeleteFramebuffers(1,&fb);
    if(depth) glDeleteRenderbuffers(1,&depth);
    if(vao) glDeleteVertexArrays(1,&vao);
    if(buffer) glDeleteBuffers(1,&buffer);
    texture=fb=depth=vao=buffer=0; ready=attempted=false; previous=nullptr; previousCount=0;
    shader.destroy();
}
}
