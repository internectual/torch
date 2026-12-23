#include "render/snow_drifts.h"
#include "game/collision.h"
#include "render/renderer.h"
#include "render/gl_wrap.h"
#include "core/console.h"
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace SnowDrifts {
namespace {
struct Vertex { Point3F p; float distance,wind; };
Shader shader;
GLuint vao=0,buffer=0;
GLsizei count=0;
bool dirty=true,attempted=false;
const CollisionTri* source=nullptr;
size_t sourceCount=0;
constexpr const char* vertex=R"GLSL(
#version 330 core
layout(location=0) in vec3 position;
layout(location=1) in vec2 profile;
uniform mat4 uView,uProjection;
uniform vec3 uCamera,uWind;
uniform float uCover;
out vec3 world;
out float alpha,grain;
void main() {
    float load=sqrt(clamp(uCover,0.0,1.0));
    float bank=1.0-smoothstep(0.0,1.5,profile.x);
    float lee=clamp(0.85+0.15*profile.y*length(uWind.xz),0.55,1.2);
    world=position+vec3(0,0.012+0.30*bank*bank*load*lee,0);
    alpha=load*(1.0-smoothstep(0.75,2.35,profile.x))*
          (1.0-smoothstep(150.0,230.0,length(position-uCamera)));
    grain=profile.x;
    gl_Position=uProjection*uView*vec4(world,1);
}
)GLSL";
constexpr const char* fragment=R"GLSL(
#version 330 core
in vec3 world;
in float alpha,grain;
uniform vec3 uSunDirection,uSunColor,uAmbient;
out vec4 color;
float hash(vec2 p) {
    vec3 q=fract(p.xyx*vec3(0.1031,0.11369,0.13787));
    q+=dot(q,q.yzx+19.19); return fract((q.x+q.y)*q.z);
}
void main() {
    vec3 n=normalize(cross(dFdx(world),dFdy(world)));
    if(n.y<0.0) n=-n;
    float fleck=hash(floor(world.xz*18.0));
    float fade=1.0-smoothstep(0.015,0.08,length(fwidth(world.xz)));
    float a=alpha*(0.88+0.12*mix(0.5,fleck,fade));
    if(a<0.003) discard;
    vec3 light=uAmbient*0.78+uSunColor*(0.28+0.65*max(dot(n,uSunDirection),0.0));
    color=vec4(vec3(0.88,0.92,0.97)*light,a);
}
)GLSL";
Point3F sub(Point3F a,Point3F b) { return {a.x-b.x,a.y-b.y,a.z-b.z}; }
float dot(Point3F a,Point3F b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
Point3F cross(Point3F a,Point3F b) { return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
Point3F mix(Point3F a,Point3F b,float t) { return {a.x+(b.x-a.x)*t,a.y+(b.y-a.y)*t,a.z+(b.z-a.z)*t}; }
float bary(Point3F p,Point3F a,Point3F b,Point3F c,int component) {
    const float den=(b.z-c.z)*(a.x-c.x)+(c.x-b.x)*(a.z-c.z);
    if(std::fabs(den)<1.e-8f) return -1;
    const float u=((b.z-c.z)*(p.x-c.x)+(c.x-b.x)*(p.z-c.z))/den;
    const float v=((c.z-a.z)*(p.x-c.x)+(a.x-c.x)*(p.z-c.z))/den;
    return component==0?u:component==1?v:1-u-v;
}
Vertex blendVertex(Vertex a,Vertex b,float t) {
    return {mix(a.p,b.p,t),a.distance+(b.distance-a.distance)*t,a.wind+(b.wind-a.wind)*t};
}
int64_t cellKey(int x,int z) { return (int64_t)((uint64_t)(uint32_t)x<<32 | (uint32_t)z); }
void build(const CollisionMesh& mesh) {
    // Index upward-facing receiver triangles in horizontal 8 m cells.
    std::unordered_map<int64_t,std::vector<size_t>> floors;
    for(size_t i=0;i<mesh.triangles.size();++i) {
        const auto& t=mesh.triangles[i];
        if(t.forceField) continue;
        const Point3F n=cross(sub(t.v1,t.v0),sub(t.v2,t.v0));
        const float length=std::sqrt(dot(n,n));
        if(length<1.e-6f || std::fabs(n.y)/length<0.55f) continue;
        const int x0=(int)std::floor(std::min({t.v0.x,t.v1.x,t.v2.x})/8);
        const int x1=(int)std::floor(std::max({t.v0.x,t.v1.x,t.v2.x})/8);
        const int z0=(int)std::floor(std::min({t.v0.z,t.v1.z,t.v2.z})/8);
        const int z1=(int)std::floor(std::max({t.v0.z,t.v1.z,t.v2.z})/8);
        if(x1-x0>128 || z1-z0>128) continue;
        for(int x=x0;x<=x1;++x) for(int z=z0;z<=z1;++z) floors[cellKey(x,z)].push_back(i);
    }
    std::vector<Vertex> vertices;
    for(const auto& wall:mesh.triangles) {
        if(wall.forceField) continue;
        Point3F wn=cross(sub(wall.v1,wall.v0),sub(wall.v2,wall.v0));
        const float wl=std::sqrt(dot(wn,wn));
        if(wl<1.e-6f || std::fabs(wn.y)/wl>0.55f) continue;
        const int x0=(int)std::floor(std::min({wall.v0.x,wall.v1.x,wall.v2.x})/8);
        const int x1=(int)std::floor(std::max({wall.v0.x,wall.v1.x,wall.v2.x})/8);
        const int z0=(int)std::floor(std::min({wall.v0.z,wall.v1.z,wall.v2.z})/8);
        const int z1=(int)std::floor(std::max({wall.v0.z,wall.v1.z,wall.v2.z})/8);
        if(x1-x0>128 || z1-z0>128) continue;
        std::vector<size_t> candidates;
        for(int x=x0;x<=x1;++x) for(int z=z0;z<=z1;++z) {
            auto it=floors.find(cellKey(x,z));
            if(it!=floors.end()) candidates.insert(candidates.end(),it->second.begin(),it->second.end());
        }
        std::sort(candidates.begin(),candidates.end());
        candidates.erase(std::unique(candidates.begin(),candidates.end()),candidates.end());
        for(size_t index:candidates) {
            const auto& floor=mesh.triangles[index];
            Point3F n=cross(sub(floor.v1,floor.v0),sub(floor.v2,floor.v0));
            const float nl=std::sqrt(dot(n,n));
            if(nl<1.e-6f || std::fabs(n.y)<nl*0.55f) continue;
            if(n.y<0) n={-n.x,-n.y,-n.z};
            n={n.x/nl,n.y/nl,n.z/nl};
            const Point3F wv[]={wall.v0,wall.v1,wall.v2};
            float h[3]; for(int i=0;i<3;++i) h[i]=dot(n,sub(wv[i],floor.v0));
            if(*std::max_element(h,h+3)<0.1f || *std::min_element(h,h+3)>0.025f) continue;
            Point3F ends[3]; int hits=0;
            for(int i=0;i<3;++i) if(std::fabs(h[i])<0.001f) ends[hits++]=wv[i];
            for(int i=0;i<3;++i) {
                int j=(i+1)%3;
                if(std::fabs(h[i])>=0.001f && std::fabs(h[j])>=0.001f &&
                   (h[i]<0)!=(h[j]<0)) ends[hits++]=mix(wv[i],wv[j],h[i]/(h[i]-h[j]));
            }
            if(hits!=2) continue;
            float start=0,end=1;
            for(int k=0;k<3;++k) {
                float a=bary(ends[0],floor.v0,floor.v1,floor.v2,k);
                float b=bary(ends[1],floor.v0,floor.v1,floor.v2,k);
                if(a<0 && b<0) { start=1; end=0; break; }
                if(a<0) start=std::max(start,a/(a-b));
                if(b<0) end=std::min(end,a/(a-b));
            }
            if(end<=start) continue;
            Point3F a=mix(ends[0],ends[1],start),b=mix(ends[0],ends[1],end);
            float dx=b.x-a.x,dz=b.z-a.z,len=std::hypot(dx,dz);
            if(len<0.02f) continue;
            int segments=std::clamp((int)std::ceil(len/1.2f),1,128);
            const float nx=-dz/len,nz=dx/len;
            for(int side=-1;side<=1;side+=2) for(int s=0;s<segments;++s) {
                constexpr float bands[]={0,0.3f,0.75f,1.5f,2.35f};
                auto make=[&](float t,float dist) {
                    Point3F p=mix(a,b,t);
                    p.x+=nx*side*dist; p.z+=nz*side*dist;
                    p.y=floor.v0.y-(n.x*(p.x-floor.v0.x)+n.z*(p.z-floor.v0.z))/n.y;
                    return Vertex{p,dist,(float)side};
                };
                for(int band=0;band<4;++band) {
                    float t0=(float)s/segments,t1=(float)(s+1)/segments;
                    std::vector<Vertex> poly={make(t0,bands[band]),make(t1,bands[band]),
                        make(t1,bands[band+1]),make(t0,bands[band+1])};
                    for(int k=0;k<3 && !poly.empty();++k) {
                        std::vector<Vertex> clipped;
                        Vertex prev=poly.back();
                        float ph=bary(prev.p,floor.v0,floor.v1,floor.v2,k);
                        for(Vertex cur:poly) {
                            float ch=bary(cur.p,floor.v0,floor.v1,floor.v2,k);
                            if((ph>=0)!=(ch>=0)) clipped.push_back(blendVertex(prev,cur,ph/(ph-ch)));
                            if(ch>=0) clipped.push_back(cur);
                            prev=cur; ph=ch;
                        }
                        poly.swap(clipped);
                    }
                    for(size_t k=2;k<poly.size();++k)
                        vertices.insert(vertices.end(),{poly[0],poly[k-1],poly[k]});
                }
            }
            if(vertices.size()>1500000) break;
        }
        if(vertices.size()>1500000) break;
    }
    glBindBuffer(GL_ARRAY_BUFFER,buffer);
    glBufferData(GL_ARRAY_BUFFER,vertices.size()*sizeof(Vertex),vertices.data(),GL_STATIC_DRAW);
    count=(GLsizei)vertices.size();
    Console::instance().printf(LogLevel::Info,"Modern snow: built %d drift vertices",count);
}
}
void render(const CollisionMesh& collision,const MatrixF& view,const MatrixF& projection,
            Point3F camera,Point3F wind,Point3F sunDirection,Point3F sunColor,Point3F ambient,float cover) {
    if(cover<=0.001f || !collision.loaded || collision.triangles.empty()) return;
    if(!attempted) {
        attempted=true;
        if(!shader.load(vertex,fragment)) return;
        GLint oldVao=0,oldBuffer=0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao); glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer);
        glGenVertexArrays(1,&vao); glGenBuffers(1,&buffer);
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER,buffer);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(Vertex),(void*)offsetof(Vertex,p));
        glEnableVertexAttribArray(1); glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,sizeof(Vertex),(void*)offsetof(Vertex,distance));
        glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer);
    }
    if(!vao) return;
    GLint program=0,oldVao=0,oldBuffer=0,srcRGB=0,dstRGB=0,srcA=0,dstA=0;
    GLboolean depth=GL_TRUE;
    const bool blend=glIsEnabled(GL_BLEND),cull=glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CURRENT_PROGRAM,&program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer); glGetBooleanv(GL_DEPTH_WRITEMASK,&depth);
    glGetIntegerv(GL_BLEND_SRC_RGB,&srcRGB); glGetIntegerv(GL_BLEND_DST_RGB,&dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcA); glGetIntegerv(GL_BLEND_DST_ALPHA,&dstA);
    if(dirty || source!=collision.triangles.data() || sourceCount!=collision.triangles.size()) {
        glBindVertexArray(vao); build(collision);
        source=collision.triangles.data(); sourceCount=collision.triangles.size(); dirty=false;
    }
    if(count>0) {
        shader.bind(); shader.setUniform("uView",view); shader.setUniform("uProjection",projection);
        shader.setUniform("uCamera",camera); shader.setUniform("uWind",wind);
        shader.setUniform("uSunDirection",sunDirection); shader.setUniform("uSunColor",sunColor);
        shader.setUniform("uAmbient",ambient); shader.setUniform("uCover",cover);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE); glDisable(GL_CULL_FACE); glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES,0,count);
    }
    glBindVertexArray(oldVao); glBindBuffer(GL_ARRAY_BUFFER,oldBuffer); glUseProgram(program);
    glDepthMask(depth); glBlendFuncSeparate(srcRGB,dstRGB,srcA,dstA);
    if(!blend) glDisable(GL_BLEND);
    if(cull) glEnable(GL_CULL_FACE);
}
void invalidate() { dirty=true; source=nullptr; sourceCount=0; count=0; }
void release() {
    if(vao) glDeleteVertexArrays(1,&vao);
    if(buffer) glDeleteBuffers(1,&buffer);
    vao=buffer=0; attempted=false; invalidate(); shader.destroy();
}
}
