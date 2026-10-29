#pragma once
// ShapeBase damage, repair, energy and presentation state (shapeBase.cc),
// and its mounted images (shapeImage.cc): the ShapeBaseImageData state
// machine as the server runs it.
#include "sim/game_base.h"
#include "core/math.h"
#include <string>
#include <vector>
#include <map>
#include <array>
#include <memory>

struct ScriptObject;

namespace DataBlockPack {
class Context;
// ShapeBaseImageData::offsetTransform from the "offset" and "rotation"
// persist fields (row-major, translation in column 3).
std::array<float, 16> imageOffsetTransform(const Context& c);
std::array<float, 16> imageEyeOffsetTransform(const Context& c);
} // namespace DataBlockPack

// ShapeBaseImageData (game/shapeBase.h) as ShapeBaseImageData::onAdd builds
// its state[] array from persist fields. Bind-pose node transforms are read
// from the DTS when needed; sequence indices and animated ShapeInstance state
// remain client-side.
struct ShapeBaseImageData {
    enum Constants { MaxStates = 31 };
    struct StateData {
        enum LoadedState { IgnoreLoaded, Loaded, NotLoaded };
        enum SpinState { IgnoreSpin, NoSpin, SpinUp, SpinDown, FullSpin };
        enum RecoilState { NoRecoil, LightRecoil, MediumRecoil, HeavyRecoil };
        std::string name; // empty: no state (the engine's NULL name)
        struct Transition {
            int loaded[2] = {-1, -1};  // NotLoaded/Loaded
            int ammo[2] = {-1, -1};    // NoAmmo/Ammo
            int target[2] = {-1, -1};  // NoTarget/Target
            int trigger[2] = {-1, -1}; // TriggerUp/Down
            int wet[2] = {-1, -1};     // NotWet/Wet
            int timeout = -1;
        } transition;
        bool ignoreLoadedForReady = false;
        bool fire = false;
        bool ejectShell = false;
        bool allowImageChange = true;
        bool scaleAnimation = true;
        bool direction = true;
        bool waitForTimeout = true;
        float timeoutValue = 0.0f;
        float energyDrain = 0.0f;
        LoadedState loaded = IgnoreLoaded;
        SpinState spin = IgnoreSpin;
        RecoilState recoil = NoRecoil;
        std::string script; // stateScript: a method on the image datablock
    };

    int id = 0;               // the datablock's SimObject id
    std::string className;
    int mountPoint = 0;
    std::array<float, 16> offsetTransform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::array<float, 16> eyeOffsetTransform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    bool useEyeOffset = false;
    bool correctMuzzleVector = true;
    std::string shapeFile; // the image shape, for its mountPoint/muzzlePoint nodes
    float mass = 0.0f;
    bool usesEnergy = false;
    float minEnergy = 2.0f;
    bool accuFire = false;
    bool isSeeker = false;
    // Seeker locking (ShapeBaseImageData): the cone, lock time and heat, the
    // minimum lock distance, and the projectile whose range bounds it.
    float seekRadius = 0, maxSeekAngle = 0, seekTime = 0, minSeekHeat = 0.4f, targetingDist = 0;
    bool useTargetAudio = true;
    std::string projectile;
    int fireState = -1; // the first state marked stateFire
    StateData state[MaxStates];

    // The datablock `name` (a name or id) when it is a ShapeBaseImageData
    // (or subclass) datablock, else nullptr.
    static std::shared_ptr<const ShapeBaseImageData> find(const std::string& name);
    // ShapeBaseImageData::lookupState: -1 for no name, 0 when unresolved.
    int lookupState(const std::string& name) const;
};

class ShapeBase : public GameBase {
public:
    enum DamageState { Enabled, Disabled, Destroyed };
    enum Constants { MaxMountedImages = 8, MaxSoundThreads = 4, MaxTriggerKeys = 6 };
    enum ShapeBaseMasks : uint32_t {
        DamageMask = GameBase::NextFreeMask,
        NoWarpMask = GameBase::NextFreeMask << 1,
        MountedMask = GameBase::NextFreeMask << 2,
        CloakMask = GameBase::NextFreeMask << 3,
        ShieldMask = GameBase::NextFreeMask << 4,
        InvincibleMask = GameBase::NextFreeMask << 5,
        SoundMaskN = GameBase::NextFreeMask << 6,
        ThreadMaskN = SoundMaskN << 4,
        ImageMaskN = ThreadMaskN << 4,
        NextFreeMask = ImageMaskN << 8,
        SoundMask = (SoundMaskN << 4) - SoundMaskN,
        ThreadMask = (ThreadMaskN << 4) - ThreadMaskN,
        ImageMask = (ImageMaskN << 8) - ImageMaskN,
    };

    // ShapeBase::MountedImage, server half (no shape instance, threads,
    // sounds or emitters: the server never creates them).
    struct MountedImage {
        std::shared_ptr<const ShapeBaseImageData> dataBlock; // null: empty slot
        int state = 0; // index into dataBlock->state
        // nextImage: pending while the current state disallows image
        // changes (the engine's InvalidImagePtr is hasNext == false).
        bool hasNext = false;
        std::shared_ptr<const ShapeBaseImageData> nextImage;
        uint32_t skinTag = 0;
        uint32_t desiredTag = 0; // client-side only; always 0 on the server
        bool loaded = false;
        uint32_t nextTeam = 0;
        bool nextLoaded = false;
        float delayTime = 0.0f;
        uint32_t fireCount = 0;
        bool triggerDown = false;
        bool ammo = false;
        bool target = false;
        bool wet = false;
        const ShapeBaseImageData::StateData& stateData() const { return dataBlock->state[state]; }
    };
    MountedImage images[MaxMountedImages];
    struct SoundThread {
        uint32_t profileId = 0; // AudioProfile datablock index relative to ObjectIdFirst
        bool playing = false;
    };
    SoundThread soundThreads[MaxSoundThreads];

    float damage = 0.0f;
    float repairRate = 0.0f;
    float repairReserve = 0.0f;
    float rechargeRate = 0.0f;
    float energy = 0.0f;
    DamageState damageState = Enabled;
    float damageFlash = 0.0f;
    Point3F shieldNormal{0, 0, 1}; // mShieldNormal: where the shield was struck
    bool blowApart = false;          // blowup(): the destruction scatters it
    Point3F damageDir{0, 0, 1};      // setMomentumVector: the damage direction
    Point3F velocity{};              // ShapeBase::getVelocity/setVelocity script state
    float whiteOut = 0.0f;
    float invincibleTime = 0.0f, invincibleSpeed = 0.0f;
    bool cloaked = false;
    bool passiveJammed = false;
    float heat = 0.0f;
    // setJammerFX: the next ShieldMask update carries the jammer effect
    // flag (and the server's effect state, never started) instead of a hit.
    bool jammerFX = false;
    bool hidden = false;
    float cameraFov = 90.0f;
    // ShapeBase::setCameraFov: clamped to the datablock's cameraMinFov/MaxFov.
    void setCameraFov(float fov);
    bool trigger[MaxTriggerKeys]{}; // mTrigger: the last move's trigger states
    float waterCoverage = 0.0f;     // mWaterCoverage (0..1 of the object's box)
    // ShapeBase::updateContainer: water drag/buoyancy plus PhysicalZone
    // gravity and applied force over the world box.
    void updateContainer();
    float drag = 0, buoyancy = 0, gravityMod = 1;
    Point3F appliedForce{0, 0, 0};
    float effectiveMass = 1.0f;
    virtual void updateMass();
    int liquidType = 0; // mLiquidType
    // ShapeBaseData's drag and density defaults (the class's constructor).
    virtual float defaultDrag() const { return 0.0f; }
    virtual float defaultDensity() const { return 1.0f; }

    float maxDamage() const { return dataFloat("maxDamage", 1.0f); }
    float maxEnergy() const { return dataFloat("maxEnergy", 0.0f); }
    bool invincible() const { return dataBool("isInvincible", false); }

    float getEnergyLevel() const { return energy; }
    float getEnergyValue() const;
    void setEnergyLevel(float level);
    void setControlDirty();
    // Empty in retail ShapeBase; Player and Item override it.
    virtual void setVelocity(const Point3F& velocity) { (void)velocity; }
    void setDamageLevel(float level);
    // Server: the damage level's effect on the damage state (Player).
    virtual void updateDamageLevel() {}
    bool playAudio(uint32_t slot, uint32_t profileId);
    bool stopAudio(uint32_t slot);

    // Seeker locks (ShapeBase::thinkAboutLocking): the shape or beacon point
    // image 0's seeker is locked on, and whether it is still tracking one.
    enum LockMode { NotLocked, LockObject, LockPosition };
    int lockMode = NotLocked;
    std::string lockTarget;
    Point3F lockPosition{0, 0, 0};
    bool tracking = false;
    struct PotentialLock {
        std::string key;
        bool isTarget = false; // a beacon (the server target set), not a shape
        uint32_t tag = 0, numTicks = 0;
    };
    std::vector<PotentialLock> potentialTargets; // newest first
    void thinkAboutLocking();
    void setLockedTarget(ShapeBase* target);
    void setLockedTargetPosition(const Point3F& position);
    int lockedTargetId() const;
    // ShapeBase::onNewDataBlock: the threads restart on the new shape; energy,
    // damage and the repair reserve start over, the shape Enabled.
    bool onNewDataBlock() override;
    // ShapeBase::onAdd: the datablock's heat (ShapeBaseData heat, 1.0).
    void readFields() override;
    void onRemove() override;
    // mWorldBox: the shape's DTS bounds through the transform.
    virtual bool worldBox(float lo[3], float hi[3]) const;
    // The world box of the shape's collision mesh (what rays and vehicles
    // strike); false when the shape has no collision detail.
    bool collisionBox(float lo[3], float hi[3]) const;
    // queueCollision / notifyCollision: %data.onCollision(%obj, %col) on
    // both sides, at most once per timeout per pair.
    void queueCollision(const std::string& other);
    void notifyCollision();
    std::map<std::string, uint64_t> collisionTimeouts;
    struct CollisionEvent { std::string object; };
    std::vector<CollisionEvent> collisionsQueued;
    // mMount: what this object is mounted on (handle), its node, and the
    // objects mounted on this one (mMount.list order: newest first).
    std::string mount;
    int mountNode = 0;
    std::vector<std::string> mounted;
    void mountObject(ShapeBase& object, int node);
    void unmountObject(ShapeBase& object);
    void unmount();
    // A mounted object follows its mount's mount point.
    void followMount();
    bool fading = false, fadeOut = false;
    float fadeTime = 0, fadeDelay = 0, fadeElapsedTime = 0, fadeVal = 1.0f;
    void startFade(float time, float delay, bool out);
    void applyDamage(float amount) { if (amount > 0) setDamageLevel(damage + amount); }
    void applyRepair(float amount);
    float getDamageValue() const;
    void setDamageState(DamageState state);
    bool setDamageState(const std::string& name);
    const char* damageStateName() const;

    // Mounted images (shapeImage.cc).
    // Virtual for Turret, which tracks its barrel (mCurrBarrel).
    virtual bool mountImage(std::shared_ptr<const ShapeBaseImageData> image, uint32_t slot, bool loaded, uint32_t skinTag);
    virtual bool unmountImage(uint32_t slot);
    const ShapeBaseImageData* getMountedImage(uint32_t slot) const { return images[slot].dataBlock.get(); }
    const ShapeBaseImageData* getPendingImage(uint32_t slot) const;
    bool isImageFiring(uint32_t slot) const;
    bool isImageReady(uint32_t slot, int ns = -1, uint32_t depth = 0) const;
    bool isImageMounted(int imageId) const;
    int getMountSlot(int imageId) const;
    uint32_t getImageSkinTag(uint32_t slot) const;
    const char* getImageState(uint32_t slot) const;
    void setImageTriggerState(uint32_t slot, bool trigger);
    bool getImageTriggerState(uint32_t slot) const;
    void setImageAmmoState(uint32_t slot, bool ammo);
    bool getImageAmmoState(uint32_t slot) const;
    void setImageTargetState(uint32_t slot, bool target);
    bool getImageTargetState(uint32_t slot) const;
    void setImageWetState(uint32_t slot, bool wet);
    bool getImageWetState(uint32_t slot) const;
    void setImageLoadedState(uint32_t slot, bool loaded);
    bool getImageLoadedState(uint32_t slot) const;
    void setImageState(uint32_t slot, uint32_t state, bool force = false);
    void updateImageState(uint32_t slot, float dt);
    uint32_t getImageFireState(uint32_t slot) const;

    // Transforms (row-major, translation in column 3). See shape_base.cpp
    // for where these approximate the engine's DTS node transforms.
    virtual std::array<float, 16> getMountTransform(uint32_t mountPoint) const;
    Point3F getAIRepairPoint() const;
    std::array<float, 16> getImageTransform(uint32_t slot) const;
    std::array<float, 16> getMuzzleTransform(uint32_t slot) const;
    std::array<float, 16> getEyeTransform() const;
    virtual void getMuzzleVector(uint32_t slot, float vec[3]) const;
    void getMuzzlePoint(uint32_t slot, float pos[3]) const;

    void processMove(const ClientMoveIn* move) override;
    void processShapeTick(); // energy and repair
    // mControllingObject: the Player whose control object this is. Such an
    // object ticks inside that player's processTick (setProcessTick(false)).
    std::string controllingObject;
    // scopeWhenSensorVisible: in a client's scope while its sensor group sees it.
    bool scopeWhenSensorVisible = false;
    bool processesTicks() const override { return controllingObject.empty(); }

    // Script threads (mScriptThread): a sequence of the shape played,
    // stopped, paused or reversed from script; a non-cyclic one reaching its
    // end calls %data.onEndSequence(%obj, %slot).
    enum { MaxScriptThreads = 4 };
    struct ScriptThread {
        enum State { Play, Stop, Pause };
        int sequence = -1;
        int state = Stop;
        bool forward = true, atEnd = false;
        float pos = 0, timeScale = 1;
    };
    ScriptThread threads[MaxScriptThreads];
    int findSequence(const std::string& name) const;
    bool setThreadSequence(uint32_t slot, int sequence, bool reset = true);
    bool playThread(uint32_t slot);
    bool stopThread(uint32_t slot);
    bool pauseThread(uint32_t slot);
    bool setThreadDir(uint32_t slot, bool forward);
    void advanceThreads(float dt);
    uint32_t packUpdate(GameConnection& connection, uint32_t mask, TorqueBitWriter& w) override;
    bool writePacketData(GameConnection& connection, TorqueBitWriter& w) override;

private:
    void setImage(uint32_t slot, std::shared_ptr<const ShapeBaseImageData> image, uint32_t skinTag, bool loaded,
                  bool ammo = false, bool triggerDown = false, bool target = false);
    void resetImageSlot(uint32_t slot);
    void scriptCallback(uint32_t slot, const std::string& function);

protected:
    bool getCorrectedAim(const std::array<float, 16>& muzzle, float result[3]) const;
};

void registerShapeBaseNatives(class TorqueScript& ts);
// The datablock's shapeFile, and a shape's TSShape::bounds (shape space).
std::string shapeFileOf(const ShapeBase& shape);
bool shapeFileBounds(const std::string& shapeFile, float lo[3], float hi[3]);
// One DTS collision detail. `vertices` are bind-pose points in Torch's shape
// frame; rawVertices preserve source points for node-pose animation.
struct ShapeCollisionHull {
    std::vector<Point3F> vertices;
    std::vector<Point3F> rawVertices;
    std::vector<std::pair<uint32_t, uint32_t>> edges;
    std::vector<std::array<uint32_t, 3>> faces;
    int32_t nodeIndex = -1;
};
struct ShapeCollisionHullData : ShapeCollisionHull {
    std::vector<ShapeCollisionHull> additional;
};
const ShapeCollisionHullData* shapeCollisionData(const std::string& shapeFile);
bool shapeCollisionNodePose(const ShapeBase& shape, int32_t nodeIndex, MatrixF& pose);
// The shape's first collision detail's bind-pose vertices, null when
// it has none (a shape without collision).
const std::vector<Point3F>* shapeCollisionHull(const std::string& shapeFile);
// The shape has Collision-N or LOS-N details (ShapeBase::castRay's meshes).
bool shapeHasCollision(const std::string& shapeFile);
