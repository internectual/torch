#pragma once
#include "core/math.h"
#include "sim/torque_math.h"

namespace ShapeNodeTransform {

// DTSLoader stores node matrices in its (x, height, forward) frame, while
// ShapeBase object transforms use Torque's (x, forward, height) frame.
inline TorqueMath::Matrix toTorque(const MatrixF& dts) {
    constexpr int axis[3] = {0, 2, 1};
    TorqueMath::Matrix result{0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,1};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) result[row * 4 + col] = dts.m[axis[row]][axis[col]];
        result[row * 4 + 3] = dts.m[axis[row]][3];
    }
    return result;
}

inline TorqueMath::Matrix inverseRigid(const TorqueMath::Matrix& matrix) {
    TorqueMath::Matrix inverse{matrix[0],matrix[4],matrix[8],0,
                               matrix[1],matrix[5],matrix[9],0,
                               matrix[2],matrix[6],matrix[10],0,
                               0,0,0,1};
    const float x = matrix[3], y = matrix[7], z = matrix[11];
    inverse[3] = -(inverse[0] * x + inverse[1] * y + inverse[2] * z);
    inverse[7] = -(inverse[4] * x + inverse[5] * y + inverse[6] * z);
    inverse[11] = -(inverse[8] * x + inverse[9] * y + inverse[10] * z);
    return inverse;
}

} // namespace ShapeNodeTransform
