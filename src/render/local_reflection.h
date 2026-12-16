#pragma once
#include "core/math.h"
struct DTSShape;
struct Shader;
namespace LocalReflection {
// The MapGenius pilot probe for the RiverDance Inferno flag room.
void update(DTSShape& shape, const MatrixF& model, Point3F camera);
bool available();
void bind(Shader* shader, bool enabled);
void release();
}
