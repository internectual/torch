#include "render/dif_lighting_instance.h"
#include <GL/glew.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <strings.h>

DIFLightingInstance::DIFLightingInstance(double startSec) {
    clock.startSec = startSec;
    clock.alarmChangedAtSec = startSec;
}

DIFLightingInstance::~DIFLightingInstance() {
    for (auto& [key, atlas] : atlases) atlas.texture.destroy();
}

bool DIFLightingInstance::setAlarm(const DTSShape& shape, bool alarm, double nowSec) {
    return clock.setAlarm(alarm && shape.interiorLighting.hasAlarmState, nowSec);
}

bool DIFLightingInstance::setLightActive(const DTSShape& shape,const std::string& name,bool active,double nowSec) {
    if (!std::isfinite(nowSec)||name.empty()) return false;
    const auto& data=shape.interiorLighting;
    const size_t count=std::min(data.lights.size(),data.lightNames.size());
    for (size_t i=0;i<count;++i) {
        if (strcasecmp(data.lightNames[i].c_str(),name.c_str())!=0) continue;
        if (data.lights[i].flags&DIFLight_Ambient) return false;
        auto existing=lightOverrides.find((uint32_t)i);
        if (existing==lightOverrides.end()&&!active) return false;
        if (existing!=lightOverrides.end()&&existing->second==active) return false;
        lightOverrides[(uint32_t)i]=active;
        lightStartedAt[(uint32_t)i]=clock.lightingTime(nowSec);
        if (i<sampleBuckets.size()) sampleBuckets[i]=INT64_MIN;
        if (i<sampleVersions.size()) ++sampleVersions[i];
        for (auto& [key,atlas]:atlases) { (void)key; atlas.bucket=INT64_MIN; }
        return true;
    }
    return false;
}

uint32_t DIFLightingInstance::animatedLightmap(int lightmap) const {
    auto it = atlases.find(difLightingPlanKey(lightmap, clock.alarm));
    return it != atlases.end() && it->second.texture.loaded ? it->second.texture.id : 0;
}

void DIFLightingInstance::prepare(const DTSShape& shape, double nowSec) {
    const DIFLightingData& data = shape.interiorLighting;
    if (data.plans.empty()) return;
    if (samples.size() != data.lights.size()) {
        samples.assign(data.lights.size(), {});
        sampleBuckets.assign(data.lights.size(), INT64_MIN);
        sampleVersions.assign(data.lights.size(), 0);
    }
    const int64_t bucket = (int64_t)std::floor(
        std::max(0.0, clock.lightingTime(nowSec) * 1000.0) / DIFLightUpdateMs);
    for (const auto& [key, plan] : data.plans) {
        if ((key & 1) != (clock.alarm ? 1 : 0)) continue;
        auto base = data.basePixels.find(key / 2);
        if (base == data.basePixels.end()) continue;
        Atlas& atlas = atlases[key];
        if (!atlas.texture.loaded) {
            atlas.rgba = base->second.rgba;
            atlas.texture.loadRaw(atlas.rgba.data(), base->second.width, base->second.height, 4);
            atlas.versions.assign(plan.lights.size(), UINT32_MAX);
            if (!atlas.texture.loaded) continue;
        }
        if (bucket == atlas.bucket) continue;
        atlas.bucket = bucket;
        bool changed = false;
        for (size_t i = 0; i < plan.lights.size(); ++i) {
            const uint32_t light = plan.lights[i];
            if (sampleBuckets[light] != bucket) {
                const DIFLightSample previous = samples[light];
                auto override=lightOverrides.find(light);
                if (override==lightOverrides.end()) {
                    sampleDIFLight(data.lights[light],data.states,
                                   (double)bucket*DIFLightUpdateMs,light,samples[light]);
                } else {
                    DIFAnimatedLight lightData=data.lights[light];
                    double timeMs=0.0;
                    if (override->second) {
                        lightData.flags|=DIFLight_Ambient;
                        auto started=lightStartedAt.find(light);
                        if (started!=lightStartedAt.end())
                            timeMs=std::max(0.0,(double)bucket*DIFLightUpdateMs-started->second*1000.0);
                    } else {
                        lightData.flags&=~DIFLight_Ambient;
                    }
                    sampleDIFLight(lightData,data.states,timeMs,light,samples[light]);
                }
                sampleBuckets[light] = bucket;
                if (previous.state != samples[light].state ||
                    !std::equal(previous.color, previous.color + 3, samples[light].color))
                    ++sampleVersions[light];
            }
            if (atlas.versions[i] != sampleVersions[light]) changed = true;
            atlas.versions[i] = sampleVersions[light];
        }
        if (!changed) continue;
        const int width = base->second.width;
        compositeDIFLightmap(plan, samples, data.stateBuffer, base->second.rgba.data(),
                             atlas.rgba.data(), width);
        // Upload only the relit surface patches.
        glBindTexture(GL_TEXTURE_2D, atlas.texture.id);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, width);
        for (const auto& surface : plan.surfaces) {
            if (surface.width <= 0 || surface.height <= 0) continue;
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, surface.x);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, surface.y);
            glTexSubImage2D(GL_TEXTURE_2D, 0, surface.x, surface.y, surface.width, surface.height,
                            GL_RGBA, GL_UNSIGNED_BYTE, atlas.rgba.data());
        }
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glGenerateMipmap(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    // Mirror the relit native texels, including padding borrowed from adjacent
    // charts, into the stitched atlas used by this instance.
    for (const auto& stitched : data.stitched) {
        if (stitched.alarm != clock.alarm) continue;
        Atlas& target = atlases[difLightingPlanKey(stitched.index, clock.alarm)];
        if (target.bucket == bucket) continue;
        target.bucket = bucket;
        std::vector<uint32_t> versions;
        for (const auto& [index, pairs] : stitched.donors) {
            auto source = atlases.find(difLightingPlanKey(index, clock.alarm));
            if (source == atlases.end() || !source->second.texture.loaded) continue;
            versions.push_back((uint32_t)index);
            versions.insert(versions.end(), source->second.versions.begin(), source->second.versions.end());
        }
        if (versions.empty() || versions == target.versions) continue;
        target.versions = std::move(versions);
        bool hasDonor = false;
        for (const auto& [index, pairs] : stitched.donors) {
            auto source = atlases.find(difLightingPlanKey(index, clock.alarm));
            if (source == atlases.end() || !source->second.texture.loaded) continue;
            if (!hasDonor) {
                if (target.rgba.empty()) target.rgba = stitched.rgba;
                hasDonor = true;
            }
            const auto& pixels = source->second.rgba;
            for (size_t p = 0; p + 1 < pairs.size(); p += 2) {
                const size_t src = size_t(pairs[p]) * 4, dst = size_t(pairs[p + 1]) * 4;
                if (src + 4 <= pixels.size() && dst + 4 <= target.rgba.size())
                    std::memcpy(target.rgba.data() + dst, pixels.data() + src, 4);
            }
        }
        if (!hasDonor) continue;
        if (!target.texture.loaded) {
            target.texture.clampToEdge = true;
            target.texture.loadRaw(target.rgba.data(), stitched.width, stitched.height, 4);
            if (target.texture.loaded) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        } else {
            glBindTexture(GL_TEXTURE_2D, target.texture.id);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, stitched.width, stitched.height,
                            GL_RGBA, GL_UNSIGNED_BYTE, target.rgba.data());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}
