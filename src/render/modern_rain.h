#pragma once
#include "core/math.h"
#include <vector>
namespace ModernRain {
struct Drop { Point4F positionSeed; Point3F velocity; };
bool render(const std::vector<Drop>& drops,const MatrixF& view,const MatrixF& projection,
            Point3F camera,Point2F size,ColorF tint,Point3F sunDirection,Point3F sunColor,Point3F ambient);
void release();
}
