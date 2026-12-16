#pragma once
#include "core/math.h"
struct CollisionMesh;
struct Shader;
namespace WeatherExposure {
void update(const CollisionMesh& collision,Point3F camera);
void bind(Shader& shader);
void bindSurface(Shader& shader);
void invalidate();
void release();
}
