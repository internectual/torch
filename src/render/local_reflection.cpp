#include "render/local_reflection.h"
#include "render/renderer.h"
#include "render/dif_lighting_instance.h"
#include "render/gl_wrap.h"
#include "core/console.h"
#include <algorithm>
#include <cmath>

namespace LocalReflection {
namespace {
// Coordinates converted from MapGenius's RiverDance room bounds to Y-up.
constexpr Point3F origin{-410.0f,181.052f,623.726f};
constexpr Point3F low{-417.0f,178.552f,616.726f}, high{-403.0f,183.552f,630.726f};
Shader captureShader;
GLuint cube=0, framebuffer=0, depth=0;
bool attempted=false, ready=false, capturedAlarm=false;
constexpr const char* vertex=R"GLSL(
#version 330 core
layout(location=0) in vec3 position;
layout(location=2) in vec2 uv;
layout(location=4) in vec2 lightUV;
uniform mat4 uMVP;
out vec2 vUV,vLightUV;
void main() { vUV=uv; vLightUV=lightUV; gl_Position=uMVP*vec4(position,1); }
)GLSL";
constexpr const char* fragment=R"GLSL(
#version 330 core
in vec2 vUV,vLightUV;
uniform sampler2D uColor,uLight;
uniform bool uHasColor;
out vec4 color;
void main() {
    vec4 base=uHasColor ? texture(uColor,vUV) : vec4(0.5,0.5,0.5,1);
    color=vec4(base.rgb*texture(uLight,vLightUV).rgb,1);
}
)GLSL";
bool nearRoom(Point3F p) {
    const float x=std::max({low.x-p.x,0.0f,p.x-high.x});
    const float y=std::max({low.y-p.y,0.0f,p.y-high.y});
    const float z=std::max({low.z-p.z,0.0f,p.z-high.z});
    return x*x+y*y+z*z<=25.0f;
}
bool initialize() {
    if(attempted) return cube && framebuffer && depth;
    attempted=true;
    if(!captureShader.load(vertex,fragment)) return false;
    glGenTextures(1,&cube); glBindTexture(GL_TEXTURE_CUBE_MAP,cube);
    for(int i=0;i<6;++i)
        glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X+i,0,GL_RGBA16F,64,64,0,GL_RGBA,GL_FLOAT,nullptr);
    glTexParameteri(GL_TEXTURE_CUBE_MAP,GL_TEXTURE_MIN_FILTER,GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP,GL_TEXTURE_WRAP_R,GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1,&framebuffer); glGenRenderbuffers(1,&depth);
    glBindRenderbuffer(GL_RENDERBUFFER,depth);
    glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH_COMPONENT24,64,64);
    glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,depth);
    return cube && framebuffer && depth;
}
}
void update(DTSShape& shape,const MatrixF& model,Point3F camera) {
    if(!nearRoom(camera)) return;
    const bool alarm=shape.interiorLightingInstance && shape.interiorLightingInstance->alarm();
    if(ready && alarm==capturedAlarm) return;
    GLint fb=0,rb=0,viewport[4],program=0,vao=0,buffer=0,active=0,tex0=0,tex1=0,texCube=0;
    GLfloat clear[4]; GLboolean mask=GL_TRUE;
    const bool depthTest=glIsEnabled(GL_DEPTH_TEST),blend=glIsEnabled(GL_BLEND);
    const bool cull=glIsEnabled(GL_CULL_FACE),scissor=glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING,&fb); glGetIntegerv(GL_RENDERBUFFER_BINDING,&rb);
    glGetIntegerv(GL_VIEWPORT,viewport); glGetIntegerv(GL_CURRENT_PROGRAM,&program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&vao); glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&buffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active); glGetFloatv(GL_COLOR_CLEAR_VALUE,clear);
    glGetBooleanv(GL_DEPTH_WRITEMASK,&mask);
    glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D,&tex0);
    glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP,&texCube);
    glActiveTexture(GL_TEXTURE1); glGetIntegerv(GL_TEXTURE_BINDING_2D,&tex1);
    glActiveTexture(GL_TEXTURE0);
    bool ok=initialize();
    if(ok) {
        glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
        glViewport(0,0,64,64); glDisable(GL_SCISSOR_TEST); glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE); glEnable(GL_DEPTH_TEST); glDepthMask(GL_TRUE);
        glClearColor(0,0,0,1);
        captureShader.bind(); captureShader.setUniform("uColor",(int32_t)0); captureShader.setUniform("uLight",(int32_t)1);
        const Point3F dirs[]={{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
        const Point3F ups[]={{0,-1,0},{0,-1,0},{0,0,1},{0,0,-1},{0,-1,0},{0,-1,0}};
        MatrixF projection; projection.perspective(1.5707963268f,1,0.1f,48);
        for(int face=0;face<6 && ok;++face) {
            glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_CUBE_MAP_POSITIVE_X+face,cube,0);
            if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE) { ok=false; break; }
            glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
            MatrixF view; view.lookAt(origin,{origin.x+dirs[face].x,origin.y+dirs[face].y,origin.z+dirs[face].z},ups[face]);
            captureShader.setUniform("uMVP",projection*view*model);
            for(auto& mesh:shape.meshes) {
                const int slot=mesh.materialIndex;
                if(slot<0 || slot>=(int)shape.materialTextures.size()) continue;
                const uint32_t flags=slot<(int)shape.materialFlags.size() ? shape.materialFlags[slot] : 0;
                if(flags&(MatFlag_Translucent|MatFlag_Additive)) continue;
                const uint32_t light=shape.lightmapTexture(mesh);
                if(!light) continue;
                const auto& texture=shape.materialTextures[slot];
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D,texture.loaded ? texture.id : 0);
                captureShader.setUniform("uHasColor",(int32_t)texture.loaded);
                glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D,light);
                mesh.render();
            }
        }
        if(ok) {
            glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_CUBE_MAP,cube);
            glGenerateMipmap(GL_TEXTURE_CUBE_MAP);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER,fb); glBindRenderbuffer(GL_RENDERBUFFER,rb);
    glViewport(viewport[0],viewport[1],viewport[2],viewport[3]); glClearColor(clear[0],clear[1],clear[2],clear[3]);
    glUseProgram(program); glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer); glDepthMask(mask);
    if(!depthTest) glDisable(GL_DEPTH_TEST);
    if(blend) glEnable(GL_BLEND);
    if(cull) glEnable(GL_CULL_FACE);
    if(scissor) glEnable(GL_SCISSOR_TEST);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,tex0); glBindTexture(GL_TEXTURE_CUBE_MAP,texCube);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D,tex1); glActiveTexture(active);
    ready=ok; capturedAlarm=alarm;
    if(ok) Console::instance().printf(LogLevel::Info,"MapGenius: captured RiverDance local reflection probe");
}
bool available() { return ready; }
void bind(Shader* shader,bool enabled) {
    if(!shader) return;
    shader->setUniform("uUseRoomReflection",(int32_t)(enabled && ready));
    if(!enabled || !ready) return;
    GLint active=0; glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    glActiveTexture(GL_TEXTURE7); glBindTexture(GL_TEXTURE_CUBE_MAP,cube); glActiveTexture(active);
    shader->setUniform("uRoomOrigin",origin); shader->setUniform("uRoomMin",low); shader->setUniform("uRoomMax",high);
}
void release() {
    if(cube) glDeleteTextures(1,&cube);
    if(framebuffer) glDeleteFramebuffers(1,&framebuffer);
    if(depth) glDeleteRenderbuffers(1,&depth);
    cube=framebuffer=depth=0; attempted=ready=capturedAlarm=false; captureShader.destroy();
}
}
