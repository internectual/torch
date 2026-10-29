#pragma once

#include "core/math.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace ShapeCollisionMath {

inline void compactVertices(std::vector<Point3F>& vertices,
                            std::vector<Point3F>* rawVertices,
                            std::vector<std::array<uint32_t,3>>& faces) {
    std::map<std::array<float,3>,uint32_t> unique;
    std::vector<Point3F> compact;
    std::vector<Point3F> compactRaw;
    std::vector<std::array<uint32_t,3>> compactFaces;
    compact.reserve(vertices.size());
    if (rawVertices) compactRaw.reserve(rawVertices->size());
    compactFaces.reserve(faces.size());
    for (const auto& face:faces) {
        std::array<std::array<float,3>,3> keys{};
        bool valid=true;
        for (size_t i=0;i<3;++i) {
            if (face[i]>=vertices.size()) { valid=false; break; }
            if (rawVertices&&face[i]>=rawVertices->size()) { valid=false; break; }
            const Point3F& point=vertices[face[i]];
            if (!std::isfinite(point.x)||!std::isfinite(point.y)||!std::isfinite(point.z)) {
                valid=false;
                break;
            }
            const Point3F& keyPoint=rawVertices?(*rawVertices)[face[i]]:point;
            if (!std::isfinite(keyPoint.x)||!std::isfinite(keyPoint.y)||!std::isfinite(keyPoint.z)) {
                valid=false;
                break;
            }
            keys[i]={keyPoint.x,keyPoint.y,keyPoint.z};
        }
        if (!valid||keys[0]==keys[1]||keys[1]==keys[2]||keys[2]==keys[0]) continue;
        std::array<uint32_t,3> remapped{};
        for (size_t i=0;i<3;++i) {
            const Point3F& point=vertices[face[i]];
            const std::array<float,3>& key=keys[i];
            auto [it,inserted]=unique.emplace(key,(uint32_t)compact.size());
            if (inserted) {
                compact.push_back(point);
                if (rawVertices) compactRaw.push_back((*rawVertices)[face[i]]);
            }
            remapped[i]=it->second;
        }
        if (remapped[0]!=remapped[1]&&remapped[1]!=remapped[2]&&remapped[2]!=remapped[0])
            compactFaces.push_back(remapped);
    }
    vertices=std::move(compact);
    if (rawVertices) *rawVertices=std::move(compactRaw);
    faces=std::move(compactFaces);
}

inline void compactVertices(std::vector<Point3F>& vertices,
                            std::vector<std::array<uint32_t,3>>& faces) {
    compactVertices(vertices,nullptr,faces);
}

inline std::vector<std::pair<uint32_t,uint32_t>> featureEdges(
    const std::vector<Point3F>& vertices,
    const std::vector<std::array<uint32_t,3>>& faces) {
    std::set<std::pair<uint32_t,uint32_t>> seen;
    std::vector<std::pair<uint32_t,uint32_t>> edges;
    for (const auto& face:faces) {
        if (face[0]>=vertices.size()||face[1]>=vertices.size()||face[2]>=vertices.size()) continue;
        for (size_t i=0;i<3;++i) {
            uint32_t a=face[i],b=face[(i+1)%3];
            if (a==b) continue;
            if (a>b) std::swap(a,b);
            if (seen.emplace(a,b).second) edges.emplace_back(a,b);
        }
    }
    return edges;
}

} // namespace ShapeCollisionMath
