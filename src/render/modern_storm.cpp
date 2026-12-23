#include "render/modern_storm.h"
#include "render/renderer.h"
#include "render/gl_wrap.h"
#include "core/engine.h"
#include "core/console.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <vector>

namespace ModernStorm {
namespace {
Shader shader, contactShader;
GLuint vao=0, buffer=0;
bool attempted=false;
constexpr const char* vertex=R"GLSL(
#version 330 core
layout(location=0) in vec3 position;
layout(location=1) in vec3 direction;
layout(location=2) in vec4 data; // side, radius, progress, energy
uniform mat4 uView,uProjection;
uniform vec3 uCamera;
out float edge,progress,energy;
void main() {
    vec3 eye=uCamera-position;
    vec3 side=cross(direction,eye);
    if(dot(side,side)<0.000001) side=cross(direction,vec3(0,0,1));
    side=normalize(side+vec3(0.0000001,0,0));
    float radius=max(data.y,length(eye)*0.00065);
    vec3 p=position+side*(data.x*radius*6.0);
    gl_Position=uProjection*uView*vec4(p,1);
    edge=data.x; progress=data.z; energy=data.w;
}
)GLSL";
constexpr const char* fragment=R"GLSL(
#version 330 core
in float edge,progress,energy;
uniform float uAge;
uniform vec3 uColor;
out vec4 color;
float pulse(float t,float decay) {
    return t<=0.0 ? 0.0 : (1.0-exp(-t/0.003))*exp(-t/decay);
}
void main() {
    float light=0.0;
    for(int i=0;i<3;i++) {
        float start=i==0?0.025:(i==1?0.105:0.195);
        float front=smoothstep(-0.004,0.003,uAge-start-progress*0.018);
        float decay=i==0?0.065:(i==1?0.060:0.068);
        light+=front*pulse(uAge-start,decay)*(1.0-0.24*float(i));
    }
    float cooling=exp(-max(0.0,uAge-0.025)/0.26)*smoothstep(0.02,0.04,uAge)*0.08;
    float x=abs(edge);
    float core=exp(-x*x*150.0);
    float halo=exp(-x*x*8.0)*0.40+exp(-x*x*2.5)*0.10;
    vec3 radiance=mix(uColor,vec3(1.0),core*0.85)*(core*3.0+halo)*(light+cooling)*energy;
    color=vec4(radiance,1.0);
}
)GLSL";
constexpr const char* contactVertex=R"GLSL(
#version 330 core
uniform mat4 uView,uProjection;
uniform vec3 uContact;
uniform float uAge,uWidth;
uniform int uKind;
out vec2 uv;
out float alpha,heat,seed;
float hash(float x) { return fract(sin(x*127.1+311.7)*43758.5453); }
void main() {
    const vec2 corners[6]=vec2[6](vec2(-1,-1),vec2(1,-1),vec2(1,1),vec2(-1,-1),vec2(1,1),vec2(-1,1));
    uv=corners[gl_VertexID];
    seed=hash(float(gl_InstanceID)+dot(uContact.xz,vec2(0.017,0.031)));
    vec3 p=uContact;
    if(uKind==0) {
        float t=max(0.0,uAge-0.065-float(gl_InstanceID)*0.004);
        float angle=seed*6.2831853;
        float spread=(0.3+2.8*sqrt(seed))*t*uWidth;
        p+=vec3(cos(angle)*spread+0.8*t*t, (2.0+4.0*seed)*t, sin(angle)*spread);
        float size=(0.22+2.8*t)*uWidth*(0.65+0.65*seed);
        vec3 right=vec3(uView[0][0],uView[1][0],uView[2][0]);
        vec3 up=vec3(uView[0][1],uView[1][1],uView[2][1]);
        p+=(right*uv.x+up*uv.y)*size;
        alpha=smoothstep(0.0,0.07,t)*(1.0-smoothstep(0.35,0.76,t))*0.13;
        heat=0.0;
    } else {
        float t=max(0.0,uAge-0.035);
        float radius=(0.55+min(t,0.35)*12.0)*uWidth;
        p+=vec3(uv.x*radius,0.08,uv.y*radius);
        alpha=exp(-t*15.0)*smoothstep(0.0,0.005,t);
        heat=1.0;
    }
    gl_Position=uProjection*uView*vec4(p,1);
}
)GLSL";
constexpr const char* contactFragment=R"GLSL(
#version 330 core
in vec2 uv;
in float alpha,heat,seed;
out vec4 color;
void main() {
    float r=length(uv);
    if(r>=1.0) discard;
    if(heat>0.5) {
        float d=(r-0.70)*13.0;
        float ring=exp(-d*d);
        float glow=exp(-r*r*7.0)+0.35*ring;
        color=vec4(0.65,0.78,1.0,alpha*glow);
    } else {
        float folds=0.78+0.14*sin(uv.x*9.0+seed*30.0)*sin(uv.y*8.0-seed*11.0);
        float density=(1.0-smoothstep(0.16,1.0,r))*folds;
        color=vec4(vec3(0.23,0.25,0.29)*folds,alpha*density);
    }
}
)GLSL";
struct Vertex { Point3F p,dir; Point4F data; };
struct Node { Point3F p; float t; };
Point3F sub(Point3F a,Point3F b) { return {a.x-b.x,a.y-b.y,a.z-b.z}; }
Point3F add(Point3F a,Point3F b,float t) { return {a.x+b.x*t,a.y+b.y*t,a.z+b.z*t}; }
float length(Point3F a) { return std::sqrt(a.x*a.x+a.y*a.y+a.z*a.z); }
uint32_t hash(uint32_t n) {
    n=(n^(n>>16))*0x7feb352du; n=(n^(n>>15))*0x846ca68bu; return n^(n>>16);
}
float random(uint32_t& n) { n=hash(n+0x9e3779b9u); return (n>>8)*(1.0f/16777216.0f); }
void subdivide(Node a,Node b,int depth,uint32_t& seed,std::vector<Node>& out) {
    if(!depth) { out.push_back(b); return; }
    Point3F mid=add(a.p,sub(b.p,a.p),0.5f);
    const float spread=length(sub(b.p,a.p))*0.32f;
    mid.x+=(random(seed)-0.5f)*spread;
    mid.z+=(random(seed)-0.5f)*spread;
    mid.y+=(random(seed)-0.5f)*spread*0.65f;
    Node m{mid,(a.t+b.t)*0.5f};
    subdivide(a,m,depth-1,seed,out); subdivide(m,b,depth-1,seed,out);
}
void append(const std::vector<Node>& nodes,float width,float energy,std::vector<Vertex>& verts) {
    for(size_t i=1;i<nodes.size();++i) {
        const auto& a=nodes[i-1]; const auto& b=nodes[i];
        Point3F dir=sub(b.p,a.p); const float len=length(dir);
        if(len<0.0001f) continue;
        dir={dir.x/len,dir.y/len,dir.z/len};
        auto v=[&](const Node& n,float side) {
            verts.push_back({n.p,dir,{side,width,n.t,energy*(1.0f-0.35f*n.t)}});
        };
        v(a,-1);v(a,1);v(b,-1);v(b,-1);v(a,1);v(b,1);
    }
}
bool initialize() {
    if(attempted) return vao && buffer;
    attempted=true;
    if(!shader.load(vertex,fragment) || !contactShader.load(contactVertex,contactFragment)) return false;
    GLint oldVao=0,oldBuffer=0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao); glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer);
    glGenVertexArrays(1,&vao); glGenBuffers(1,&buffer);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(Vertex),(void*)offsetof(Vertex,p));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1,3,GL_FLOAT,GL_FALSE,sizeof(Vertex),(void*)offsetof(Vertex,dir));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2,4,GL_FLOAT,GL_FALSE,sizeof(Vertex),(void*)offsetof(Vertex,data));
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer);
    if(vao && buffer) Console::instance().printf(LogLevel::Info,"Modern storm: initialized channel and contact rendering");
    return vao && buffer;
}
}
void render(Point3F cloud,Point3F contact,float age,float width,ColorF color,
            const MatrixF& view,const MatrixF& projection) {
    const float span=length(sub(contact,cloud));
    if(!std::isfinite(span) || span<1.0f || !std::isfinite(age) || age<0.0f || age>0.85f ||
       !std::isfinite(width) || !initialize()) return;
    uint32_t seed=hash(std::bit_cast<uint32_t>(contact.x)^hash(std::bit_cast<uint32_t>(contact.z)));
    std::vector<Node> trunk{{cloud,0.0f}};
    subdivide(trunk.front(),{contact,1.0f},5,seed,trunk);
    std::vector<Vertex> verts;
    width=std::clamp(width,0.08f,8.0f);
    append(trunk,width,1.0f,verts);
    for(int k=0;k<9;k++) {
        const size_t at=3+(size_t)(random(seed)*24);
        const Node a=trunk[at];
        const float angle=random(seed)*6.2831853f, reach=span*(0.06f+0.14f*random(seed))*(1.0f-a.t*0.45f);
        Node b{{a.p.x+std::cos(angle)*reach,a.p.y-reach*(0.7f+random(seed)),a.p.z+std::sin(angle)*reach},
               std::min(1.0f,a.t+reach/span)};
        std::vector<Node> fork{a};
        subdivide(a,b,3,seed,fork);
        append(fork,width*0.43f,0.58f,verts);
    }
    GLint program=0,oldVao=0,oldBuffer=0,src=0,dst=0,srcA=0,dstA=0;
    GLboolean depth=GL_TRUE;
    const bool blend=glIsEnabled(GL_BLEND),cull=glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CURRENT_PROGRAM,&program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer); glGetBooleanv(GL_DEPTH_WRITEMASK,&depth);
    glGetIntegerv(GL_BLEND_SRC_RGB,&src); glGetIntegerv(GL_BLEND_DST_RGB,&dst);
    glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcA); glGetIntegerv(GL_BLEND_DST_ALPHA,&dstA);
    shader.bind(); shader.setUniform("uView",view); shader.setUniform("uProjection",projection);
    shader.setUniform("uCamera",Engine::instance().renderer().cameraPos);
    shader.setUniform("uAge",age); shader.setUniform("uColor",Point3F{color.r,color.g,color.b});
    glEnable(GL_BLEND); glBlendFunc(GL_ONE,GL_ONE); glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glBufferData(GL_ARRAY_BUFFER,verts.size()*sizeof(Vertex),verts.data(),GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES,0,(GLsizei)verts.size());
    contactShader.bind();
    contactShader.setUniform("uView",view); contactShader.setUniform("uProjection",projection);
    contactShader.setUniform("uContact",contact); contactShader.setUniform("uAge",age);
    contactShader.setUniform("uWidth",std::clamp(width,0.4f,2.0f));
    glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
    contactShader.setUniform("uKind",(int32_t)0);
    glDrawArraysInstanced(GL_TRIANGLES,0,6,48);
    glBlendFunc(GL_SRC_ALPHA,GL_ONE);
    contactShader.setUniform("uKind",(int32_t)1);
    glDrawArrays(GL_TRIANGLES,0,6);
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer); glUseProgram(program);
    glDepthMask(depth); glBlendFuncSeparate(src,dst,srcA,dstA);
    if(!blend) glDisable(GL_BLEND);
    if(cull) glEnable(GL_CULL_FACE);
}
void release() {
    if(vao) glDeleteVertexArrays(1,&vao);
    if(buffer) glDeleteBuffers(1,&buffer);
    vao=buffer=0; attempted=false; shader.destroy(); contactShader.destroy();
}
}
