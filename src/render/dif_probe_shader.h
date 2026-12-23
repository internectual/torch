#pragma once
// Surface probe sampling adapted from MapGenius interiorProbeSampling.ts.
static const char* difProbeGLSL = R"PROBE(

in vec3 vDifProbe;
flat in vec3 vDifReceiverNormal;
uniform sampler2DArray difProbeDirections;
uniform highp sampler2D difProbeVisibility;
vec4 probeRecord(int index) {
  int width = textureSize(difProbeVisibility, 0).x;
  return texelFetch(difProbeVisibility, ivec2(index % width, index / width), 0);
}
// Walk the ray through the small BSP clipped to this cube. An air leaf
// advances to its exit plane; solid absorbs the probe. No traversal stack.
bool probeIsVisible(int root, vec3 receiver, vec3 corner) {
  if (root <= 0) return root == 0;
  float t = 0.0;
  for (int step = 0; step < 128 && t < 1.0; ++step) {
    float exitT = 1.0;
    int node = root;
    for (int depth = 0; depth < 128 && node > 0; ++depth) {
      vec4 plane = probeRecord(node);
      float a = dot(plane.xyz, receiver) + plane.w;
      float b = dot(plane.xyz, corner) + plane.w;
      // Probe centers often sit exactly on a floor plane in the native BSP.
      if (abs(a) < 2.e-6) a = 0.0;
      if (abs(b) < 2.e-6) b = 0.0;
      bool front = max(a, b) > 0.0 || (a == 0.0 && b == 0.0);
      if (min(a, b) < 0.0 && max(a, b) > 0.0) {
        float split = a / (a - b);
        front = (split > t) ? a > 0.0 : b > 0.0;
        if (split > t) exitT = min(exitT, split);
      }
      vec2 children = probeRecord(node + 1).xy;
      node = int(front ? children.x : children.y);
    }
    if (node == -1) return false;
    t = exitT;
  }
  return true;
}
// Look up the receiver's convex leaf once. At a plane tie, the side a ray
// enters depends on its endpoint, so retain exact clipping there.
int receiverProbeLeaf(int node) {
  for (int depth = 0; depth < 128 && node > 0; ++depth) {
    vec4 plane = probeRecord(node);
    float side = dot(plane.xyz,vDifProbe) + plane.w;
    if (abs(side) <= 2.e-6) return 0;
    vec2 children = probeRecord(node+1).xy;
    node = int(side > 0.0 ? children.x : children.y);
  }
  return node;
}
float rectangularProbeWeights(int axes, inout vec3 f) {
  if (axes == 64) return 1.0;
  ivec3 bits = ivec3(1,2,4);
  bvec3 low = notEqual(ivec3(axes) & bits,ivec3(0));
  bvec3 high = notEqual(ivec3(axes >> 3) & bits,ivec3(0));
  vec3 weights = mix(mix(vec3(1.),1.-f,low),f,high);
  f = mix(mix(f,vec3(0.),low),vec3(1.),high);
  return weights.x * weights.y * weights.z;
}
vec4 filteredProbe(vec3 uv, float zWeight, bool full) {
  float layer = 1.0;
  return mix(textureLod(difProbeDirections,uv,0.0),
             textureLod(difProbeDirections,uv+vec3(0.,0.,layer),0.0), zWeight);
}
// The probe texture filters light and both visibility measurements together.
// Missing corners have zero energy, so normalize room light by their presence.
float probePresence(int mask, vec3 f) {
  if (mask == 255) return 1.0;
  ivec4 bits = ivec4(1,2,4,8);
  vec4 lo = vec4(notEqual(ivec4(mask) & bits,ivec4(0)));
  vec4 hi = vec4(notEqual(ivec4(mask >> 4) & bits,ivec4(0)));
  vec2 s = 1.0-f.xy;
  return dot(vec4(s.x*s.y,f.x*s.y,s.x*f.y,f.x*f.y),mix(lo,hi,f.z));
}
vec4 sampleLocalRoomResponse(out vec4 roomColor, out float openSky, out float ambientExposure, out float valid) {
  roomColor = vec4(0.0);
  openSky = 1.0;
  ambientExposure = 1.0;
  valid = 1.0;
  ivec3 base = ivec3(floor(vDifProbe.xyz));
  ivec3 size = textureSize(difProbeDirections, 0);
  size.y /= 7;
  ivec3 cellSize = size + 1, cube = base + 1;
  if (any(lessThan(cube, ivec3(0))) || any(greaterThanEqual(cube, cellSize))) return vec4(0.0);
  int id = cube.x + cellSize.x * (cube.y + cellSize.y * cube.z);
  vec4 cubeData = probeRecord(id / 2);
  vec2 info = (id % 2 == 0) ? cubeData.xy : cubeData.zw;
  int visibility = int(info.x);
  if (visibility == -2) return vec4(0.0); // This entire cube has open sky.
  int masks = int(info.y), present = masks & 255, blocked = masks >> 8;
  int known = 255, axes = 64;
  if (visibility != 0) {
    int leaf = receiverProbeLeaf(visibility);
    if (leaf == -1) {
      openSky = 0.0;
      ambientExposure = 0.0;
      valid = 0.0;
      return vec4(0.0);
    }
    int descriptor = leaf < -2 ? -3 - leaf : 0;
    known = descriptor & 255;
    axes = descriptor >> 8;
  }
  // A baker-skipped solid corner can lie on the same BSP plane as the
  // receiver's air leaf. The solid mask overrides that leaf's corner cache.
  if ((known & blocked) != 0) {
    known &= ~blocked;
    axes = 0;
  }
  int uncertain = 255 & ~(known | blocked);
  vec3 fraction = fract(vDifProbe.xyz);
  vec3 receiver = normalize(vDifReceiverNormal);
  vec3 axisWeights = receiver * receiver;
  vec3 lobes[3];
  for (int axis = 0; axis < 3; axis++) lobes[axis] = vec3(0.0);
  float visibleWeight = 0.0, coveredWeight = 0.0, ambientCover = 0.0, total = 0.0;
  vec3 f = fraction;
  float visible = -1.0;
  if (uncertain == 0 && axes != 0 && all(greaterThanEqual(base,ivec3(0))) && all(lessThan(base+1,size)))
    visible = rectangularProbeWeights(axes,f);
  if (visible >= 0.0) {
    vec3 uv = vec3((vec2(base.xy)+f.xy+0.5) / vec2(size.x,7*size.y), base.z);
    vec4 header = filteredProbe(uv,f.z,present == 255);
    visibleWeight = visible;
    coveredWeight = header.a * visible;
    roomColor.rgb = header.rgb * visible;
    float presence = probePresence(present,f);
    total = presence * visible;
    for (int axis=0; axis<3; axis++) {
      if (axisWeights[axis] < 1.e-6) continue;
      int side = 2*axis + int(receiver[axis] < 0.0);
      vec4 lobe = filteredProbe(uv+vec3(0.,float(1+side)/7.,0.),f.z,present == 255);
      ambientCover = lobe.a * visible;
      lobes[axis] = visible * vec3((255.0*lobe.xy-128.0*presence) * (2.5 / 127.0), lobe.z);
    }
  } else for (int i = 0; i < 8; i++) {
    ivec3 corner = ivec3(i & 1, (i >> 1) & 1, i >> 2);
    ivec3 cell = base + corner;
    vec3 weights = mix(1.0 - fraction, fraction, vec3(corner));
    float w = weights.x * weights.y * weights.z;
    if (w <= 0.0) continue;
    int bit = 1 << i;
    if ((known & bit) == 0 && ((uncertain & bit) == 0 || !probeIsVisible(visibility, vDifProbe, vec3(cell)))) continue;
    // A visible empty corner can admit sky. A corner across a wall has no vote.
    visibleWeight += w;
    if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, size))) continue;
    vec4 probe = texelFetch(difProbeDirections, cell, 0);
    if (probe.a == 0.0) continue;
    coveredWeight += w * probe.a;
    roomColor.rgb += w * probe.rgb;
    total += w;
    float cornerAmbientCover = 0.0;
    // Axis-aligned DIF faces need only their own front hemisphere.
    for (int axis = 0; axis < 3; axis++) {
      if (axisWeights[axis] < 1.e-6) continue;
      int side = 2 * axis + int(receiver[axis] < 0.0);
      ivec3 address = cell + ivec3(0, (1 + side) * size.y, 0);
      vec4 packedLobe = texelFetch(difProbeDirections, address, 0);
      cornerAmbientCover = packedLobe.a;
      lobes[axis] += w * vec3((255.0 * packedLobe.xy - 128.0) * (2.5 / 127.0), packedLobe.z);
    }
    ambientCover += w * cornerAmbientCover;
  }
  // A receiver with no visible probe corners has no sample to filter.
  if (visibleWeight <= 0.0) {
    ambientExposure = 0.0;
    openSky = 0.0;
    valid = 0.0;
    return vec4(0.0);
  }
  ambientExposure = clamp(1.0 - ambientCover / visibleWeight, 0.0, 1.0);
  openSky = clamp(1.0 - coveredWeight / visibleWeight, 0.0, 1.0);
  roomColor.rgb /= max(total, 1.e-6);
  roomColor.a = min(1.0, 2.0 * total);
  vec3 tangent = vec3(0.0);
  float share = 0.0;
  for (int axis = 0; axis < 3; axis++) {
    if (axisWeights[axis] < 1.e-6) continue;
    vec3 face = vec3(0.0), slope = vec3(0.0);
    face[axis] = sign(receiver[axis]);
    slope[(axis + 1) % 3] = lobes[axis].x;
    slope[(axis + 2) % 3] = lobes[axis].y;
    // Rotate the axis hemisphere's tangent into the polygon tangent plane
    // by the shortest arc. The three lobes then refer to the same receiver.
    slope -= (face + receiver) * dot(slope, receiver) / (1.0 + dot(face, receiver));
    tangent += axisWeights[axis] * slope;
    share += axisWeights[axis] * lobes[axis].z;
  }
  return vec4(tangent, share) / max(0.5, total);
}
vec4 sampleLocalRoomResponse(out vec4 roomColor, out float openSky, out float ambientExposure) {
  float valid;
  return sampleLocalRoomResponse(roomColor, openSky, ambientExposure, valid);
}
)PROBE";
