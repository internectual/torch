#pragma once
#include "core/math.h"
#include <cstdint>
#include <vector>

// Render-only ice crystals used in place of the stock precipitation sprites.
namespace ModernSnow {
bool render(const std::vector<Point4F>& flakes, const MatrixF& view, const MatrixF& projection,
            Point3F camera, Point2F size, ColorF tint, Point3F sunDirection,
            Point3F sunColor, Point3F ambient, float time);
void release();
void clearContacts();
void addContact(Point3F position, Point3F normal, float time, float seed, bool water);
void renderContacts(const MatrixF& view, const MatrixF& projection, Point3F camera,
                    Point3F sunDirection, Point3F sunColor, Point3F ambient, float time, float size);
}
