#include "render/modern_rain.h"
#include "render/renderer.h"
#include "render/gl_wrap.h"
#include "render/weather_exposure.h"
#include "core/console.h"
#include <algorithm>

namespace ModernRain {
namespace {
Shader shader;
GLuint vao=0,buffer=0;
bool attempted=false;
constexpr const char* vertex=R"GLSL(
#version 330 core
layout(location=0) in vec4 origin;
layout(location=1) in vec3 velocity;
uniform mat4 uView,uProjection;
uniform vec3 uCamera;
uniform vec2 uSize;
uniform sampler2D uExposure;
uniform bool uHasExposure;
uniform vec3 uExposureCenter;
out vec2 uv;
out vec3 world,ray;
out float fade,seed;
void main() {
    const vec2 corners[6]=vec2[6](vec2(-1,0),vec2(1,0),vec2(1,1),vec2(-1,0),vec2(1,1),vec2(-1,1));
    uv=corners[gl_VertexID];
    seed=origin.w;
    vec3 eye=uCamera-origin.xyz;
    float dist=length(eye);
    ray=normalize(-eye+vec3(0,0.00001,0));
    vec3 side=cross(velocity,ray);
    if(dot(side,side)<0.00001) side=cross(velocity,vec3(0,0,1));
    side=normalize(side);
    float shutter=clamp(uSize.y*mix(0.038,0.050,seed),0.0,0.038);
    vec3 tail=-velocity*shutter;
    // Match MapGenius's size-to-radius mapping. Halving it here made streaks
    // visibly thinner than the reference.
    float radius=uSize.x*mix(0.17,0.29,seed);
    world=origin.xyz+tail*uv.y+side*uv.x*radius*(0.28+0.72*sin(3.14159*uv.y));
    fade=smoothstep(0.15,0.8,dist)*(1.0-smoothstep(95.0,160.0,dist));
    if(uHasExposure) {
        vec2 uv=(origin.xz-uExposureCenter.xz)/352.0+0.5;
        if(all(greaterThanEqual(uv,vec2(0))) && all(lessThanEqual(uv,vec2(1)))) {
            float roof=texture(uExposure,uv).r;
            fade*=smoothstep(roof-0.08,roof+0.08,origin.y);
        }
    }
    gl_Position=uProjection*uView*vec4(world,1);
}
)GLSL";
constexpr const char* fragment=R"GLSL(
#version 330 core
in vec2 uv;
in vec3 world,ray;
in float fade,seed;
uniform vec3 uCamera,uSunDirection,uSunColor,uAmbient;
uniform vec4 uTint;
out vec4 color;
void main() {
    float edge=1.0-smoothstep(0.12,1.0,abs(uv.x));
    float ends=smoothstep(0.0,0.16,uv.y)*(1.0-smoothstep(0.50,1.0,uv.y));
    float backlit=pow(max(dot(normalize(ray),uSunDirection),0.0),4.0);
    float glint=pow(max(0.0,1.0-abs(uv.x+0.2)),8.0);
    vec3 sky=mix(vec3(0.39,0.48,0.59),uTint.rgb,0.62);
    vec3 light=sky*1.0344+uSunColor*(0.297*backlit+0.08*glint);
    float alpha=edge*ends*fade*uTint.a*mix(0.60,1.0,seed);
    if(alpha<0.003) discard;
    color=vec4(light,alpha);
}
)GLSL";
bool initialize() {
    if(attempted) return vao!=0;
    attempted=true;
    if(!shader.load(vertex,fragment)) return false;
    GLint oldVao=0,oldBuffer=0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao); glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer);
    glGenVertexArrays(1,&vao); glGenBuffers(1,&buffer);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,4,GL_FLOAT,GL_FALSE,sizeof(Drop),(void*)offsetof(Drop,positionSeed));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1,3,GL_FLOAT,GL_FALSE,sizeof(Drop),(void*)offsetof(Drop,velocity));
    glVertexAttribDivisor(0,1); glVertexAttribDivisor(1,1);
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer);
    if(vao) Console::instance().printf(LogLevel::Info,"Modern rain: initialized illuminated streaks");
    return vao!=0;
}
}
bool render(const std::vector<Drop>& drops,const MatrixF& view,const MatrixF& projection,
            Point3F camera,Point2F size,ColorF tint,Point3F sunDirection,Point3F sunColor,Point3F ambient) {
    if(drops.empty()) return true;
    if(!initialize()) return false;
    GLint program=0,oldVao=0,bufferBinding=0,srcRGB=0,dstRGB=0,srcA=0,dstA=0,active=0,texture=0;
    GLboolean depth=GL_TRUE;
    const bool blend=glIsEnabled(GL_BLEND),cull=glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CURRENT_PROGRAM,&program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&bufferBinding); glGetBooleanv(GL_DEPTH_WRITEMASK,&depth);
    glGetIntegerv(GL_BLEND_SRC_RGB,&srcRGB); glGetIntegerv(GL_BLEND_DST_RGB,&dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcA); glGetIntegerv(GL_BLEND_DST_ALPHA,&dstA);
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active); glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    shader.bind(); shader.setUniform("uView",view); shader.setUniform("uProjection",projection);
    shader.setUniform("uCamera",camera); shader.setUniform("uSize",size); shader.setUniform("uTint",tint);
    shader.setUniform("uSunDirection",sunDirection); shader.setUniform("uSunColor",sunColor); shader.setUniform("uAmbient",ambient);
    WeatherExposure::bind(shader);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA); glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glBufferData(GL_ARRAY_BUFFER,drops.size()*sizeof(Drop),drops.data(),GL_STREAM_DRAW);
    glDrawArraysInstanced(GL_TRIANGLES,0,6,(GLsizei)drops.size());
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,bufferBinding); glUseProgram(program); glDepthMask(depth);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,texture); glActiveTexture(active);
    glBlendFuncSeparate(srcRGB,dstRGB,srcA,dstA);
    if(!blend) glDisable(GL_BLEND);
    if(cull) glEnable(GL_CULL_FACE);
    return true;
}
void release() {
    if(vao) glDeleteVertexArrays(1,&vao);
    if(buffer) glDeleteBuffers(1,&buffer);
    vao=buffer=0; attempted=false; shader.destroy();
}
}
