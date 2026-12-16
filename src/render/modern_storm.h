#pragma once
#include "core/math.h"

namespace ModernStorm {
void render(Point3F cloud, Point3F contact, float age, float width, ColorF color,
            const MatrixF& view, const MatrixF& projection);
void release();
}
