#pragma once
#include "core/math.h"
struct CollisionMesh;
namespace SnowDrifts {
void render(const CollisionMesh& collision,const MatrixF& view,const MatrixF& projection,
            Point3F camera,Point3F wind,Point3F sunDirection,Point3F sunColor,Point3F ambient,float cover);
void invalidate();
void release();
}
