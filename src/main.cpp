// How Many Frames Off? (by taiagoglazer): when you die, finds the closest moment a click would have saved
// you and tells you how many frames early or late you were, like "7.21 frames late".
//
// How it works:
//   1. On every physics tick the mod saves a snapshot of your player (the same
//      PlayerCheckpoint data practice mode uses), the player physics calls GD
//      made that tick (move, collide, rotate), and every click with its exact
//      position inside the tick. Clicks are timed by how far the player's
//      clock had moved through the tick, so Click Between Frames' mid-tick clicks work too.
//   2. When you die, it rewinds the player to a snapshot from shortly before and
//      replays those calls with your real clicks, splitting a tick wherever a
//      click landed inside it, the same way Click Between Frames does. If that replay doesn't die on the same tick you
//      really did, it can't be trusted and nothing is shown.
//   3. Then it moves your last click earlier and later, a whole tick at a time,
//      until a replay survives. Then it narrows down (bisection) to the exact
//      fraction of a tick where the click starts working.
//   4. If you didn't click near the death at all, it does the same with an added
//      click before the death instead.
//
//   Everything happens after you're already dead, so it can't change your attempt.

#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/RingObject.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/MDPopup.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "progress.hpp"

using namespace geode::prelude;

namespace {

constexpr int kPopupTag = 0xF7A3E;
constexpr int kAchievementTag = 0xF7A3F;
constexpr size_t kListedAchievements = 50;
constexpr int kMaxTicks = 600;        // history kept, about 2.5 s at 240 TPS
constexpr int kPhysicsTPS = 240;      // GD 2.2 physics ticks per second
constexpr int kClickWindow = 150;     // a click this many ticks before death still counts as "your click"
constexpr int kSurviveTicks = 48;     // replay must live this many ticks past the real death
constexpr int kPastTicks = 6;         // living this much longer means you cleared what killed you
constexpr int kMinSearchTicks = 32;   // always search at least this far, so debug can report bigger misses
constexpr int kRefineSteps = 10;      // bisection steps, 1/1024 tick precision

enum class OpType { Update, Collide, PostCollision, Rotate };

struct Op {
    OpType type;
    float dt = 0.f;
    bool flag = false; // ignoreDamage for Collide, betweenSteps for PostCollision
    int player = 0;    // 0 = player 1, 1 = player 2 (duals)
    int outside = 0;   // how many of the tick's outside changes happened before this call
};

struct Button {
    bool down;
    bool pre;       // already in the snapshot of the tick it's timed at
    int player = 0;
    bool split = false;   // happened partway through the player's movement (Click Between Frames)
    double frac = 0.0;    // how far through the tick
    double time[2] = {0, 0};  // both players' clock and x at the click, to work out frac
    float x[2] = {0, 0};
};

// Where a level object was on one tick. Moving, rotating, scaling and toggled
// objects change between ticks, so the replay puts them back where they were.
struct ObjState {
    GameObject* obj = nullptr;
    double x = 0, y = 0;
    float rotX = 0, rotY = 0, scaleX = 1, scaleY = 1;
    bool disabled = false, disabled2 = false, groupDisabled = false;
    bool rectDirty = true;
    CCRect rect;       // the hitbox GD had worked out
    CCPoint last;      // where it was the step before (moving platforms push you by the difference)

    static ObjState read(GameObject* o) {
        return {o, o->m_positionX, o->m_positionY, o->getRotationX(), o->getRotationY(),
                o->getScaleX(), o->getScaleY(), o->m_isDisabled, o->m_isDisabled2, o->m_isGroupDisabled,
                o->m_isObjectRectDirty, o->m_objectRect, o->m_lastPosition};
    }
    bool same(ObjState const& o) const {
        return x == o.x && y == o.y && rotX == o.rotX && rotY == o.rotY && scaleX == o.scaleX
            && scaleY == o.scaleY && disabled == o.disabled && disabled2 == o.disabled2
            && groupDisabled == o.groupDisabled && last.x == o.last.x && last.y == o.last.y
            && (rectDirty || o.rectDirty || (rect.origin.x == o.rect.origin.x && rect.origin.y == o.rect.origin.y
                && rect.size.width == o.rect.size.width && rect.size.height == o.rect.size.height));
    }
    void apply() const {
        auto o = obj;
        auto cur = read(o);
        if (cur.same(*this) && cur.rectDirty == rectDirty) return;
        if (cur.x != x || cur.y != y) {
            o->setPosition({static_cast<float>(x), static_cast<float>(y)});
            o->m_positionX = x;
            o->m_positionY = y;
        }
        if (cur.rotX != rotX) o->setRotationX(rotX);
        if (cur.rotY != rotY) o->setRotationY(rotY);
        if (cur.scaleX != scaleX) o->setScaleX(scaleX);
        if (cur.scaleY != scaleY) o->setScaleY(scaleY);
        o->m_isDisabled = disabled;
        o->m_isDisabled2 = disabled2;
        o->m_isGroupDisabled = groupDisabled;
        o->m_lastPosition = last;
        o->m_objectRect = rect;
        o->m_isObjectRectDirty = rectDirty;
        o->m_isOrientedBoxDirty = true;
    }
};

// Physics values restored directly on top of the checkpoint load, in case the
// checkpoint load leaves any of them out.
struct PhysState {
    double yVelocity = 0, fallSpeed = 0, gravity = 0, yVelocityRelated = 0, yVelocityBeforeSlope = 0;
    float gravityMod = 0, vehicleSize = 1, playerSpeed = 0, rotation = 0;
    bool upsideDown = false, onGround = false, rising = false, jumpBuffered = false;
    CCPoint position, nodePosition;

    static PhysState read(PlayerObject* p) {
        PhysState s;
        s.yVelocity = p->m_yVelocity;
        s.fallSpeed = p->m_fallSpeed;
        s.gravity = p->m_gravity;
        s.yVelocityRelated = p->m_yVelocityRelated;
        s.yVelocityBeforeSlope = p->m_yVelocityBeforeSlope;
        s.gravityMod = p->m_gravityMod;
        s.vehicleSize = p->m_vehicleSize;
        s.playerSpeed = p->m_playerSpeed;
        s.rotation = p->getRotation();
        s.upsideDown = p->m_isUpsideDown;
        s.onGround = p->m_isOnGround;
        s.rising = p->m_isRising;
        s.jumpBuffered = p->m_jumpBuffered;
        s.position = p->m_position;
        s.nodePosition = p->getPosition();
        return s;
    }
    void apply(PlayerObject* p) const {
        p->m_yVelocity = yVelocity;
        p->m_fallSpeed = fallSpeed;
        p->m_gravity = gravity;
        p->m_yVelocityRelated = yVelocityRelated;
        p->m_yVelocityBeforeSlope = yVelocityBeforeSlope;
        p->m_gravityMod = gravityMod;
        p->m_vehicleSize = vehicleSize;
        p->m_playerSpeed = playerSpeed;
        p->setRotation(rotation);
        p->m_isUpsideDown = upsideDown;
        p->m_isOnGround = onGround;
        p->m_isRising = rising;
        p->m_jumpBuffered = jumpBuffered;
        p->m_position = position;
        p->setPosition(nodePosition);
    }
};

// Whether an orb, pad or portal has been used. GD keeps this on the object, so without
// putting it back, the replay can't fire an orb you already hit.
struct Activation {
    EnhancedGameObject* obj = nullptr;
    bool activated = false, byPlayer1 = false, byPlayer2 = false;

    static Activation read(EnhancedGameObject* o) {
        return {o, o->m_activated, o->m_activatedByPlayer1, o->m_activatedByPlayer2};
    }
    void apply() const {
        obj->m_activated = activated;
        obj->m_activatedByPlayer1 = byPlayer1;
        obj->m_activatedByPlayer2 = byPlayer2;
    }
};

// The player's orb, pad and dash state.
struct OrbState {
    std::vector<GameObject*> touching;
    std::unordered_set<int> touched, used;
    bool ringJumped = false, touchedRing = false, touchedCustomRing = false, stateRingJump = false;
    bool touchedGravity = false, touchedPad = false, usedThisStep = false, dashing = false;
    double dashX = 0, dashY = 0, dashAngle = 0, dashStartTime = 0, spiderFlipTime = 0, totalTime = 0;
    DashRingObject* dashRing = nullptr;
    GameObject* lastPortal = nullptr;

    static OrbState read(PlayerObject* p) {
        OrbState s;
        if (p->m_touchingRings) {
            for (auto o : CCArrayExt<GameObject*>(p->m_touchingRings)) s.touching.push_back(o);
        }
        s.touched = p->m_touchedRings;
        s.used = p->m_usedRings;
        s.ringJumped = p->m_ringJumpedSincePress;
        s.touchedRing = p->m_touchedRing;
        s.touchedCustomRing = p->m_touchedCustomRing;
        s.stateRingJump = p->m_stateRingJump;
        s.touchedGravity = p->m_touchedGravityPortal;
        s.touchedPad = p->m_touchedPad;
        s.usedThisStep = p->m_usedRingThisStep;
        s.dashing = p->m_isDashing;
        s.dashX = p->m_dashX;
        s.dashY = p->m_dashY;
        s.dashAngle = p->m_dashAngle;
        s.dashStartTime = p->m_dashStartTime;
        s.spiderFlipTime = p->m_lastSpiderFlipTime;
        s.totalTime = p->m_totalTime;
        s.dashRing = p->m_dashRing;
        s.lastPortal = p->m_lastActivatedPortal;
        return s;
    }
    void apply(PlayerObject* p) const {
        if (p->m_touchingRings) {
            p->m_touchingRings->removeAllObjects();
            for (auto o : touching) p->m_touchingRings->addObject(o);
        }
        p->m_touchedRings = touched;
        p->m_usedRings = used;
        p->m_ringJumpedSincePress = ringJumped;
        p->m_touchedRing = touchedRing;
        p->m_touchedCustomRing = touchedCustomRing;
        p->m_stateRingJump = stateRingJump;
        p->m_touchedGravityPortal = touchedGravity;
        p->m_touchedPad = touchedPad;
        p->m_usedRingThisStep = usedThisStep;
        p->m_isDashing = dashing;
        p->m_dashX = dashX;
        p->m_dashY = dashY;
        p->m_dashAngle = dashAngle;
        p->m_dashStartTime = dashStartTime;
        p->m_lastSpiderFlipTime = spiderFlipTime;
        p->m_totalTime = totalTime;
        p->m_dashRing = dashRing;
        p->m_lastActivatedPortal = lastPortal;
    }
};

// Every plain physics field on the player. The checkpoint covers most of these, but loading it
// has side effects (switching modes resets speeds, for example), so each one is put back after.
#define PLAYER_FIELDS(X) \
    X(m_wasTeleported) X(m_fixGravityBug) X(m_reverseSync) X(m_yVelocityBeforeSlope) X(m_dashX) \
    X(m_dashY) X(m_dashAngle) X(m_dashStartTime) X(m_dashRing) X(m_slopeStartTime) \
    X(m_justPlacedStreak) X(m_maybeLastGroundObject) X(m_lastCollisionBottom) X(m_lastCollisionTop) \
    X(m_lastCollisionLeft) X(m_lastCollisionRight) X(m_prevCollisionBottom) X(m_prevCollisionTop) \
    X(m_currentSlope2) X(m_preLastGroundObject) X(m_slopeAngle) X(m_slopeSlidingMaybeRotated) \
    X(m_collidedObject) X(m_lastGroundObject) X(m_collidingWithLeft) X(m_collidingWithRight) \
    X(m_maybeSavedPlayerFrame) X(m_scaleXRelated2) X(m_groundYVelocity) X(m_yVelocityRelated) \
    X(m_scaleXRelated3) X(m_collidingBetweenSteps) X(m_scaleXRelated4) X(m_scaleXRelated5) \
    X(m_isCollidingWithSlope) X(m_isBallRotating) X(m_noPotentialSlope) X(m_currentPotentialSlope) \
    X(m_currentSlope) X(m_slopeCenterOffset) X(m_collidingWithSlopeId) X(m_slopeIsDownhill) \
    X(m_slopeAngleRadians) X(m_rotationSpeed) X(m_rotateSpeed) X(m_isRotating) X(m_ballSpinning) \
    X(m_speedMultiplier) X(m_yStart) X(m_gravity) X(m_gameModeChangedTime) X(m_ringJumpedSincePress) \
    X(m_hasStartedFalling) X(m_maybeCanRunIntoBlocks) X(m_landedSinceFlip) X(m_checkpointTimeout) \
    X(m_lastJumpTime) X(m_lastFlipTime) X(m_lastSpiderFlipTime) X(m_accelerationOrSpeed) \
    X(m_snapDistance) X(m_usedRingThisStep) X(m_objectSnappedTo) X(m_specialGroundHit) \
    X(m_streakStrokeWidth) X(m_slopeRotation) X(m_currentSlopeYVelocity) X(m_lastSlopeSnapY) \
    X(m_lastSlopeSnapOffset) X(m_lastSlopeSnapAtFarEdge) X(m_lastSlopeSnapAtNearEdge) \
    X(m_isAccelerating) X(m_isCurrentSlopeTop) X(m_collidedTopMinY) X(m_collidedBottomMaxY) \
    X(m_collidedLeftMaxX) X(m_collidedRightMinX) X(m_fadeOutStreak) X(m_maybeIsColliding) \
    X(m_jumpBuffered) X(m_stateRingJump) X(m_wasJumpBuffered) X(m_wasRobotJump) X(m_stateJumpBuffered) \
    X(m_statePreJump) X(m_touchedRing) X(m_touchedCustomRing) X(m_touchedGravityPortal) \
    X(m_brokeBlockSincePress) X(m_touchedPad) X(m_yVelocity) X(m_fallSpeed) X(m_isOnSlope) \
    X(m_wasOnSlope) X(m_slopeVelocity) X(m_slopeResnapped) X(m_isShip) X(m_isBird) X(m_isBall) \
    X(m_isDart) X(m_isRobot) X(m_isSpider) X(m_isUpsideDown) X(m_isOnGround) X(m_isGoingLeft) \
    X(m_isSideways) X(m_isSwing) X(m_reverseCooldown) X(m_maybeReverseSpeed) X(m_reverseSyncStep) \
    X(m_ballRollSpeed) X(m_isDashing) X(m_dashFireFrame) X(m_groundObjectMaterial) X(m_vehicleSize) \
    X(m_playerSpeed) X(m_lastPlayerPos) X(m_lastPortalPos) X(m_lastRotation) X(m_touchingGround) \
    X(m_lastLandTime) X(m_decelerationRamp) X(m_isRising) X(m_lastGroundXDeltaTime) \
    X(m_decreaseBoostSlide) X(m_isLocked) X(m_controlsDisabled) X(m_lastGroundedPos) \
    X(m_lastActivatedPortal) X(m_hasEverJumped) X(m_hasEverHitRing) X(m_totalTime) X(m_diagonalYStep) \
    X(m_followRelated) X(m_followSampleTimer) X(m_stateOnGround) X(m_unusedFloatA80) X(m_stateBoostY) \
    X(m_stateBoostX) X(m_stateNoWallPush) X(m_stateScale) X(m_platformerXVelocity) X(m_holdingRight) \
    X(m_holdingLeft) X(m_leftPressedFirst) X(m_platformXMove) X(m_hasPlatformMomentum) \
    X(m_platformMomentum) X(m_forcedSlopeSlide) X(m_isSliding) X(m_slopeSpeedBonus) X(m_isOnIce) \
    X(m_platformRideTime) X(m_wasTouchingGround) X(m_wasCollidingTopOrBottom) X(m_slopeJumpCount) \
    X(m_slopeJumpResetTime) X(m_changedDirectionsTime) X(m_slopeEndTime) X(m_isMoving) \
    X(m_forcedSlideLeft) X(m_forcedSlideRight) X(m_lastSlideLeft) X(m_slideSlopeAngle) \
    X(m_stateNoAutoJump) X(m_stateDartSlide) X(m_stateHitHead) X(m_stateFlipGravity) X(m_gravityMod) \
    X(m_stateForce) X(m_stateForceVector) X(m_affectedByForces) X(m_lastMovedTime) X(m_fixRobotJump) \
    X(m_iconRequestID) X(m_isOutOfBounds) X(m_fallStartY)

struct PlayerFields {
#define X(f) decltype(PlayerObject::f) f;
    PLAYER_FIELDS(X)
#undef X
    CCPoint lastPosition;
    bool logsEmpty = true;
    decltype(PlayerObject::m_potentialSlopeMap) slopes;
    decltype(PlayerObject::m_rotateObjectsRelated) rotateObjects;

    static bool noLogs(PlayerObject* p) {
        for (auto d : {p->m_collisionLogTop, p->m_collisionLogBottom, p->m_collisionLogLeft, p->m_collisionLogRight})
            if (d && d->count() > 0) return false;
        return true;
    }
    static void clearLogs(PlayerObject* p) {
        for (auto d : {p->m_collisionLogTop, p->m_collisionLogBottom, p->m_collisionLogLeft, p->m_collisionLogRight})
            if (d) d->removeAllObjects();
    }
    void read(PlayerObject* p) {
#define X(f) f = p->f;
        PLAYER_FIELDS(X)
#undef X
        lastPosition = p->m_lastPosition;
        logsEmpty = noLogs(p);
        slopes = p->m_potentialSlopeMap;
        rotateObjects = p->m_rotateObjectsRelated;
    }
    void apply(PlayerObject* p) const {
#define X(f) p->f = f;
        PLAYER_FIELDS(X)
#undef X
        p->m_lastPosition = lastPosition;
        if (logsEmpty) clearLogs(p);
        p->m_potentialSlopeMap = slopes;
        p->m_rotateObjectsRelated = rotateObjects;
        p->m_isObjectRectDirty = true;
        p->m_isOrientedBoxDirty = true;
    }
};

// Physics state GD keeps on the level instead of the player. The current speed is one of
// these: without putting it back, a speed portal you already passed does nothing in the replay.
#define LAYER_FIELDS(X) \
    X(m_timeModRelated) X(m_timeModRelated2) X(m_lastActivatedPortal1) X(m_lastActivatedPortal2) \
    X(m_portalY) X(m_maxPortalY) X(m_lastModeHeight) X(m_flyGroundActive) X(m_isFreeMode) X(m_gravityRelated) \
    X(m_unlinkDualGravity) X(m_dualRelated) X(m_player1GoingSideways) X(m_player1GoingLeft) \
    X(m_isFlipped) X(m_levelFlipProgress) X(m_inSecondHalfOfFlipAnimation) X(m_isFlipping) \
    X(m_flyCameraY) X(m_flyCameraTargetY) X(m_portalYDuringZoom) X(m_isDualMode)
// These just tick along with the level, so the replay sets them every tick.
#define LAYER_CLOCKS(X) \
    X(m_totalTime) X(m_levelTime) X(m_commandIndex) X(m_stepCommandIndex) X(m_currentProgress) X(m_timeWarp)

struct LayerSnap {
#define X(f) decltype(GJGameState::f) f;
    LAYER_FIELDS(X)
    LAYER_CLOCKS(X)
#undef X
    void read(GJBaseGameLayer* l) {
#define X(f) f = l->m_gameState.f;
        LAYER_FIELDS(X)
        LAYER_CLOCKS(X)
#undef X
    }
    void applyClocks(GJBaseGameLayer* l) const {
#define X(f) l->m_gameState.f = f;
        LAYER_CLOCKS(X)
    }
    void apply(GJBaseGameLayer* l) const {
        LAYER_FIELDS(X)
#undef X
        applyClocks(l);
    }
};

// Everything needed to put one player back exactly as it was at the start of a tick's physics.
struct PlayerSnap {
    Ref<PlayerCheckpoint> snap;
    PhysState phys;
    OrbState orbs;
    PlayerFields fields;
    std::map<int, bool> holding;
    float x = 0.f, y = 0.f;

    static PlayerSnap take(PlayerObject* p) {
        PlayerSnap s;
        s.snap = PlayerCheckpoint::create();
        p->saveToCheckpoint(s.snap);
        s.phys = PhysState::read(p);
        s.orbs = OrbState::read(p);
        s.fields.read(p);
        s.holding = p->m_holdingButtons;
        s.x = p->getPositionX();
        s.y = p->getPositionY();
        return s;
    }
    void load(PlayerObject* p) const {
        // Loading a checkpoint only ever turns a mode on. GD expects the old one to be off
        // already: otherwise its icon stays visible (a robot stuck on top of the cube).
        if (p->m_isShip && !fields.m_isShip) p->toggleFlyMode(false, true);
        if (p->m_isBird && !fields.m_isBird) p->toggleBirdMode(false, true);
        if (p->m_isBall && !fields.m_isBall) p->toggleRollMode(false, true);
        if (p->m_isDart && !fields.m_isDart) p->toggleDartMode(false, true);
        if (p->m_isRobot && !fields.m_isRobot) p->toggleRobotMode(false, true);
        if (p->m_isSpider && !fields.m_isSpider) p->toggleSpiderMode(false, true);
        if (p->m_isSwing && !fields.m_isSwing) p->toggleSwingMode(false, true);
        p->loadFromCheckpoint(snap);
        if (!p->m_isShip && fields.m_isShip) p->toggleFlyMode(true, true);
        if (!p->m_isBird && fields.m_isBird) p->toggleBirdMode(true, true);
        if (!p->m_isBall && fields.m_isBall) p->toggleRollMode(true, true);
        if (!p->m_isDart && fields.m_isDart) p->toggleDartMode(true, true);
        if (!p->m_isRobot && fields.m_isRobot) p->toggleRobotMode(true, true);
        if (!p->m_isSpider && fields.m_isSpider) p->toggleSpiderMode(true, true);
        if (!p->m_isSwing && fields.m_isSwing) p->toggleSwingMode(true, true);
        phys.apply(p);
        orbs.apply(p);
        fields.apply(p);
        p->m_holdingButtons = holding;
    }
};

// The parts of a player that GD changes outside the recorded calls (level triggers, moving
// platforms, its own step loop). Comparing them between calls shows what changed there.
struct Mark {
    CCPoint node, pos, last;
    double yVel = 0;
    float speed = 0, gravityMod = 0;
    bool upsideDown = false, onGround = false, noLogs = true;
    int top = 0, bottom = 0, left = 0, right = 0;

    static Mark read(PlayerObject* p) {
        return {p->getPosition(), p->m_position, p->m_lastPosition, p->m_yVelocity, p->m_playerSpeed, p->m_gravityMod,
                p->m_isUpsideDown, p->m_isOnGround, PlayerFields::noLogs(p),
                p->m_lastCollisionTop, p->m_lastCollisionBottom, p->m_lastCollisionLeft, p->m_lastCollisionRight};
    }
};

struct Outside {
    int player = 0;
    Mark a, b;  // before and after

    bool any() const {
        return !(a.node.x == b.node.x && a.node.y == b.node.y && a.pos.x == b.pos.x && a.pos.y == b.pos.y
            && a.last.x == b.last.x && a.last.y == b.last.y && a.yVel == b.yVel && a.speed == b.speed
            && a.gravityMod == b.gravityMod && a.upsideDown == b.upsideDown && a.onGround == b.onGround
            && a.noLogs == b.noLogs && a.top == b.top && a.bottom == b.bottom && a.left == b.left && a.right == b.right);
    }
    void apply(PlayerObject* p) const {
        // A platform only carries you if you're standing on it like you really were.
        bool moved = a.node.x != b.node.x || a.node.y != b.node.y || a.pos.x != b.pos.x || a.pos.y != b.pos.y;
        if (moved && p->m_isOnGround == a.onGround) {
            auto node = p->getPosition();
            auto pos = p->m_position;
            p->m_position = ccp(pos.x + (b.pos.x - a.pos.x), pos.y + (b.pos.y - a.pos.y));
            p->setPosition({node.x + (b.node.x - a.node.x), node.y + (b.node.y - a.node.y)});
            p->m_isObjectRectDirty = true;
            p->m_isOrientedBoxDirty = true;
        }
        if (a.last.x != b.last.x || a.last.y != b.last.y) {
            auto node = p->getPosition();
            p->m_lastPosition = ccp(node.x + (b.last.x - b.node.x), node.y + (b.last.y - b.node.y));
        }
        if (a.yVel != b.yVel) p->m_yVelocity = b.yVel;
        if (a.speed != b.speed) p->m_playerSpeed = b.speed;
        if (a.gravityMod != b.gravityMod) p->m_gravityMod = b.gravityMod;
        if (a.upsideDown != b.upsideDown) p->m_isUpsideDown = b.upsideDown;
        if (a.onGround != b.onGround) p->m_isOnGround = b.onGround;
        if (!a.noLogs && b.noLogs) PlayerFields::clearLogs(p);
        if (a.top != b.top) p->m_lastCollisionTop = b.top;
        if (a.bottom != b.bottom) p->m_lastCollisionBottom = b.bottom;
        if (a.left != b.left) p->m_lastCollisionLeft = b.left;
        if (a.right != b.right) p->m_lastCollisionRight = b.right;
    }
};

struct Tick {
    PlayerSnap players[2];  // [1] only filled in dual mode
    bool dual = false;
    LayerSnap layer;
    std::vector<Outside> outside;     // changes GD made between the recorded calls, in order
    int outsideBefore = 0;            // how many of those are already in the snapshot
    bool captured = false, collided = false;
    std::vector<Op> ops;          // top-level player physics calls, in order
    std::vector<Button> buttons;  // jump presses/releases during this tick, in order
    std::vector<ObjState> objs;   // level objects near the player, as the player physics saw them
    std::vector<ObjState> objsHit; // the ones that changed again before collisions were checked
    std::vector<Activation> acts; // which nearby orbs, pads and portals were already used
};

struct State {
    std::deque<Tick> ticks;
    int baseTick = 0;      // global index of ticks.front()
    int tickCount = 0;     // global index of the next tick
    bool recording = false;
    int depth = 0;
    bool inCommands = false;  // inside GD's command step (processCommands) for the current tick
    bool pending = false;
    int deathTick = -1;
    int deathPlayer = 0;
    GameObject* killer = nullptr;
    Mark mark[2];            // each player as the last recorded call left it
    bool markValid[2] = {false, false};
    float startPercent = 0.f; // where this run started (start position or checkpoint)
    bool loggedSkip = false;
    std::set<std::pair<int, GameObject*>> survived;  // hits that didn't kill you (noclip), by tick
    bool measure = true;
    int runTicks = 0;
    bool noclipped = false;
    bool runEnded = false;
};

State& g = *new State;
bool g_simulating = false;
bool g_simDied = false;
GameObject* g_simKiller = nullptr;
int g_simTick = 0;

// Objects that move during the replay window: per tick, where to put them.
std::map<int, std::vector<ObjState>> g_objPlan;
std::map<int, std::vector<ObjState>> g_objPlanHit;  // same, changes just before collisions

// Diagnostics for the replay with your real inputs.
struct Divergence {
    int tick = -1;
    float dx = 0, dy = 0;
};
Divergence* g_divergence = nullptr;

constexpr float kObjRange = 450.f;  // record objects this far left/right of the player

bool tracksObject(GameObject* o) {
    switch (o->m_objectType) {
        case GameObjectType::Decoration:
        case GameObjectType::Modifier:
        case GameObjectType::EnterEffectObject:
            return false;
        default:
            return true;
    }
}

void captureObjects(GJBaseGameLayer* layer, float px, std::vector<ObjState>& out, std::vector<Activation>& acts) {
    int n = std::min<int>(layer->m_activeObjectsCount, static_cast<int>(layer->m_activeObjects.size()));
    for (int i = 0; i < n; ++i) {
        auto o = layer->m_activeObjects[i];
        if (!o || !tracksObject(o)) continue;
        if (std::abs(o->m_positionX - px) > kObjRange) continue;
        out.push_back(ObjState::read(o));
        if (auto e = typeinfo_cast<EnhancedGameObject*>(o)) acts.push_back(Activation::read(e));
    }
}

bool settingEnabled() { return Mod::get()->getSettingValue<bool>("enabled"); }
int settingThreshold() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("threshold")); }
int settingFrameRate() { return std::max<int>(1, static_cast<int>(Mod::get()->getSettingValue<int64_t>("frame-rate"))); }
bool settingShowMeter() { return Mod::get()->getSettingValue<bool>("show-meter"); }
float settingHoldTime() { return static_cast<float>(Mod::get()->getSettingValue<double>("hold-time")); }
bool settingDebug() { return Mod::get()->getSettingValue<bool>("debug"); }
bool settingShowFarOff() { return Mod::get()->getSettingValue<bool>("show-very-far-off"); }
float settingMinPercent() { return static_cast<float>(Mod::get()->getSettingValue<double>("min-percent")); }
bool settingMilliseconds() { return Mod::get()->getSettingValue<bool>("milliseconds"); }
float settingMinRun() { return static_cast<float>(Mod::get()->getSettingValue<double>("min-run")); }
float settingPopupScale() { return static_cast<float>(Mod::get()->getSettingValue<double>("popup-scale")); }
int settingMaxTime() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("max-time")); }
bool settingAchievements() { return Mod::get()->getSettingValue<bool>("achievements"); }
int settingAchievementTries() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("achievement-tries")); }

void resetHistory() {
    g = State{};
    g.measure = settingEnabled();
}

Tick* tickAt(int i) {
    if (i < g.baseTick || i >= g.tickCount) return nullptr;
    return &g.ticks[i - g.baseTick];
}

// 0 for player 1, 1 for player 2 while in dual mode, -1 for anything else.
int playerIndex(PlayerObject* p) {
    auto pl = PlayLayer::get();
    if (!pl || !p) return -1;
    if (p == pl->m_player1) return 0;
    if (p == pl->m_player2 && pl->m_gameState.m_isDualMode) return 1;
    return -1;
}

PlayerObject* playerAt(GJBaseGameLayer* layer, int i) {
    return i == 0 ? layer->m_player1 : layer->m_player2;
}

bool shouldRecord(PlayerObject* p) {
    return !g_simulating && g.recording && !g.ticks.empty() && playerIndex(p) >= 0;
}

// Notes anything that changed a player since the last recorded call.
void noteOutside(GJBaseGameLayer* layer) {
    if (g.ticks.empty()) return;
    bool dual = layer->m_gameState.m_isDualMode;
    for (int k = 0; k < 2; ++k) {
        auto p = playerAt(layer, k);
        if (!p || (k == 1 && !dual)) { g.markValid[k] = false; continue; }
        auto now = Mark::read(p);
        if (g.markValid[k]) {
            Outside o{k, g.mark[k], now};
            if (o.any()) g.ticks.back().outside.push_back(o);
        }
        g.mark[k] = now;
        g.markValid[k] = true;
    }
}

void setMarks(GJBaseGameLayer* layer) {
    for (int k = 0; k < 2; ++k) {
        auto p = playerAt(layer, k);
        g.markValid[k] = p && (k == 0 || layer->m_gameState.m_isDualMode);
        if (g.markValid[k]) g.mark[k] = Mark::read(p);
    }
}

struct Clock {
    double time[2] = {0, 0};
    float x[2] = {0, 0};
    static Clock read(GJBaseGameLayer* layer) {
        Clock c;
        for (int k = 0; k < 2; ++k)
            if (auto p = playerAt(layer, k)) { c.time[k] = p->m_totalTime; c.x[k] = p->getPositionX(); }
        return c;
    }
};

// Records one top-level player physics call into the current tick.
// In GD 2.2091 the player physics runs between processCommands calls.
// Calls made from inside another recorded call (for example by Click Between
// Frames) are part of that call, so they aren't recorded separately.
template <class F>
auto recordOp(PlayerObject* p, Op op, F&& call) {
    // Calls inside the command step happen before the tick's snapshot, so they're already in it.
    if (!shouldRecord(p) || g.depth > 0 || g.inCommands) return call();
    GJBaseGameLayer* layer = PlayLayer::get();
    auto& t = g.ticks.back();
    op.player = playerIndex(p);

    // The level objects exactly as this tick's movement and collisions are about to see them.
    if (!t.captured) {
        t.captured = true;
        captureObjects(layer, layer->m_player1->getPositionX(), t.objs, t.acts);
    }
    if (op.type == OpType::Collide && !t.collided) {
        t.collided = true;
        for (auto& s : t.objs) {
            auto cur = ObjState::read(s.obj);
            if (!cur.same(s) || cur.rectDirty != s.rectDirty) t.objsHit.push_back(cur);
        }
    }

    noteOutside(layer);
    op.outside = static_cast<int>(t.outside.size());
    t.ops.push_back(op);
    size_t firstButton = t.buttons.size();
    int tickIndex = g.tickCount;
    auto before = Clock::read(layer);

    ++g.depth;
    struct Guard {
        GJBaseGameLayer* layer;
        size_t firstButton;
        int tickIndex;
        Clock before;
        ~Guard() {
            if (g.depth > 0) --g.depth;
            if (g.ticks.empty() || g.tickCount != tickIndex) return;  // the level was reset
            setMarks(layer);
            // Place clicks made during this call by how much of the movement was already done.
            auto after = Clock::read(layer);
            auto& bs = g.ticks.back().buttons;
            for (size_t i = firstButton; i < bs.size(); ++i) {
                double f = 0.0;
                for (int k = 0; k < 2; ++k) {
                    double span = after.time[k] - before.time[k], done = bs[i].time[k] - before.time[k];
                    if (!(span > 1e-9)) { span = after.x[k] - before.x[k]; done = bs[i].x[k] - before.x[k]; }
                    if (std::abs(span) > 1e-6) f = std::max(f, done / span);
                }
                bs[i].frac = std::clamp(f, 0.0, 0.9999);
            }
        }
    } guard{layer, firstButton, tickIndex, before};
    return call();
}

template <class F>
bool recordButton(PlayerObject* p, bool down, F&& call) {
    if (!shouldRecord(p)) return call();
    GJBaseGameLayer* layer = PlayLayer::get();
    auto& t = g.ticks.back();
    Button b{down, g.inCommands, playerIndex(p)};
    if (g.depth > 0) {
        auto c = Clock::read(layer);
        b.split = true;
        for (int k = 0; k < 2; ++k) { b.time[k] = c.time[k]; b.x[k] = c.x[k]; }
    } else if (!g.inCommands && !t.ops.empty()) {
        // After this tick's physics: counts from the next tick, whose snapshot already has it.
        b.pre = true;
        b.frac = 1.0;
    }
    t.buttons.push_back(b);
    if (g.depth > 0) return call();
    // What the click itself changes isn't an outside change.
    noteOutside(layer);
    int tickIndex = g.tickCount;
    bool r = call();
    if (!g.ticks.empty() && g.tickCount == tickIndex) setMarks(layer);
    return r;
}

std::string opsString(int tick) {
    std::string s;
    if (auto t = tickAt(tick)) {
        for (auto& op : t->ops) s += "UCPR"[static_cast<int>(op.type)];
        for (auto& b : t->buttons) s += b.down ? '+' : '-';
    }
    return s.empty() ? "(none)" : s;
}

// ---------- Replay ----------

struct Event {
    double time;  // in ticks: integer part = tick, fraction = how far through the tick
    bool down;
    bool pre = false;  // already part of that tick's snapshot
    int player = 0;
    bool split = false;  // splits the tick even right at its start
};

void sortEvents(std::vector<Event>& evs) {
    std::stable_sort(evs.begin(), evs.end(), [](Event const& a, Event const& b) { return a.time < b.time; });
}

// Your real clicks as timed events.
std::vector<Event> realEvents(int from, int to) {
    std::vector<Event> out;
    for (int i = from; i <= to; ++i) {
        auto t = tickAt(i);
        if (!t) continue;
        for (auto& b : t->buttons) out.push_back({i + b.frac, b.down, b.pre, b.player, b.split});
    }
    sortEvents(out);
    return out;
}

void applyButton(GJBaseGameLayer* layer, Event const& e) {
    if (e.player == 1 && !layer->m_gameState.m_isDualMode) return;
    auto p = playerAt(layer, e.player);
    if (!p) return;
    if (e.down) p->pushButton(PlayerButton::Jump);
    else p->releaseButton(PlayerButton::Jump);
}

void runOp(GJBaseGameLayer* layer, Op const& op, float dt, bool rotate) {
    auto p = playerAt(layer, op.player);
    if (!p || (op.player == 1 && !layer->m_gameState.m_isDualMode)) return;
    switch (op.type) {
        case OpType::Update: p->update(dt); break;
        case OpType::Collide: layer->checkCollisions(p, dt, op.flag); break;
        case OpType::PostCollision: p->postCollision(dt, op.flag); break;
        case OpType::Rotate: if (rotate) p->updateRotation(dt); break;
    }
}

// How a tick with clicks inside it was split between the players.
struct SplitState {
    bool split[2] = {false, false};
    CCPoint pos[2];
    float rotDt = 0.f;
};

// Moves both players through one tick with clicks inside it, the same way Click Between Frames
// does: the movement is cut at every click, the extra collision checks can't kill you, and a
// player who is only buffering a click isn't split at all.
// Adapted from Click Between Frames (MIT), see THIRD_PARTY_NOTICES.md.
void splitUpdate(GJBaseGameLayer* layer, float dt, std::vector<Event> const& evs, int tick, SplitState& st) {
    constexpr double kTiny = std::numeric_limits<float>::min();
    bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
    PlayerObject* ps[2] = {layer->m_player1, dual ? layer->m_player2 : nullptr};
    bool anyPress = false, anyRelease = false, rings = false, grounded[2] = {false, false};
    for (auto& e : evs) (e.down ? anyPress : anyRelease) = true;
    for (auto p : ps) if (p && p->m_touchingRings && p->m_touchingRings->count()) rings = true;
    for (int k = 0; k < 2; ++k) {
        auto p = ps[k];
        if (!p) continue;
        grounded[k] = p->m_isOnGround;
        st.pos[k] = p->getPosition();
        st.split[k] = grounded[k] || p->m_isDashing || p->m_isDart || p->m_isBird || p->m_isShip || p->m_isSwing
            || (p->m_isRobot && anyRelease) || (rings && anyPress);
    }

    size_t next = 0;
    double done = 0.0;
    bool first = true;
    while (true) {
        size_t groupEnd = next;
        double at = 1.0;
        if (next < evs.size()) {
            at = std::clamp(evs[next].time - tick, 0.0, 1.0);
            while (groupEnd < evs.size() && std::abs(evs[groupEnd].time - evs[next].time) < 1e-9) ++groupEnd;
        }
        bool last = next >= evs.size();
        float sub = static_cast<float>(dt * std::clamp(at - done, kTiny, 1.0));
        st.rotDt = sub;
        for (int k = 0; k < 2; ++k) {
            auto p = ps[k];
            if (!p) continue;
            if (!st.split[k]) {
                if (last) p->update(dt);
            } else {
                p->update(sub);
                if (!last) {
                    if (first && ((p->m_yVelocity < 0) != p->m_isUpsideDown)) p->m_isOnGround = grounded[k];
                    layer->checkCollisions(p, !p->m_isOnSlope || p->m_isDart ? 0.f : dt, true);
                    p->updateRotation(sub);
                    PlayerFields::clearLogs(p);
                    p->m_lastCollisionTop = p->m_lastCollisionBottom = -1;
                    p->m_lastCollisionLeft = p->m_lastCollisionRight = -1;
                }
            }
            if (g_simDied) return;
        }
        if (last) return;
        for (; next < groupEnd; ++next) applyButton(layer, evs[next]);
        done = at;
        first = false;
    }
}

// Runs one tick with the given clicks inside it.
void runTick(GJBaseGameLayer* layer, Tick const* real, std::vector<Op> const& ops, std::vector<Event> const& evs, int tick) {
    // Clicks right on the tick boundary simply come first. The rest cut the tick.
    std::vector<Event> inside;
    for (auto& e : evs) {
        if (inside.empty() && !e.split && e.time - tick < 1e-6) applyButton(layer, e);
        else inside.push_back(e);
    }
    auto put = [&](int tk, auto& plan) {
        if (auto it = plan.find(tk); it != plan.end())
            for (auto& s : it->second) s.apply();
    };
    SplitState st;
    bool didSplit = false, collided = false;
    int outside = real ? real->outsideBefore : 0;
    for (auto& op : ops) {
        if (real) {
            for (; outside < op.outside; ++outside) {
                auto& o = real->outside[outside];
                if (auto p = playerAt(layer, o.player); p && (o.player == 0 || layer->m_gameState.m_isDualMode)) o.apply(p);
            }
        }
        if (op.type == OpType::Collide && !collided) {
            collided = true;
            put(tick, g_objPlanHit);
        }
        if (op.type == OpType::Update && !inside.empty()) {
            if (op.player == 0 && !didSplit) {
                didSplit = true;
                splitUpdate(layer, op.dt, inside, tick, st);
            }
            // Player 2 was already moved together with player 1.
        } else if (op.type == OpType::Rotate && st.split[op.player]) {
            runOp(layer, op, st.rotDt, true);
            if (auto p = playerAt(layer, op.player)) p->m_lastPosition = st.pos[op.player];
        } else {
            runOp(layer, op, op.dt, true);
        }
        if (g_simDied) return;
    }
}

// Replays from the snapshot at tick `start` until `end` with the given clicks.
// Returns the tick a player died on, or nothing if they survived.
std::optional<int> simulate(GJBaseGameLayer* layer, int start, int end, std::vector<Event> const& events) {
    auto first = tickAt(start);
    if (!first || !first->players[0].snap) return start;
    if (first->dual && !first->players[1].snap) return start;

    // Ticks from the real death on reuse the physics calls of the last full tick.
    auto last = tickAt(g.deathTick - 1);
    if (!last || last->ops.empty()) return start;
    std::vector<Op> const& tmpl = last->ops;

    first->layer.apply(layer);
    layer->m_gameState.m_isDualMode = first->dual;
    first->players[0].load(layer->m_player1);
    layer->m_player1->m_isDead = false;
    if (first->dual) {
        first->players[1].load(layer->m_player2);
        layer->m_player2->m_isDead = false;
    }
    // Loading a player can touch the level's state too.
    first->layer.apply(layer);
    g_simDied = false;
    g_simKiller = nullptr;

    // Mark orbs, pads and portals used or unused as they were at the start tick (an object
    // that only came into range later uses its first record).
    std::unordered_set<EnhancedGameObject*> seen;
    for (int i = start; i <= g.deathTick; ++i) {
        if (auto t = tickAt(i)) {
            for (auto& a : t->acts)
                if (seen.insert(a.obj).second) a.apply();
        }
    }

    size_t ev = 0;
    // Skip inputs before the start, and the start tick's command-step inputs (already in the snapshot).
    while (ev < events.size() && (events[ev].time < start || (events[ev].pre && events[ev].time < start + 1e-9))) ++ev;

    for (int i = start; i < end; ++i) {
        g_simTick = i;
        // Put moving level objects where they were on this tick.
        if (auto it = g_objPlan.find(i); it != g_objPlan.end()) {
            for (auto& s : it->second) s.apply();
        }

        std::vector<Op> const* ops = &tmpl;
        Tick const* real = nullptr;
        if (i <= g.deathTick) {
            if (auto t = tickAt(i)) {
                t->layer.applyClocks(layer);
                // What GD changed before this tick's snapshot (the start tick's is already in).
                if (i > start) {
                    for (int n = 0; n < t->outsideBefore; ++n) {
                        auto& o = t->outside[n];
                        if (auto p = playerAt(layer, o.player); p && (o.player == 0 || layer->m_gameState.m_isDualMode)) o.apply(p);
                    }
                }
                if (i < g.deathTick && !t->ops.empty()) { ops = &t->ops; real = t; }
            }
        }
        std::vector<Event> evs;
        while (ev < events.size() && events[ev].time < i + 1) evs.push_back(events[ev++]);
        // Clicks from the command step come before the snapshot the path is compared with.
        while (!evs.empty() && evs.front().pre && evs.front().time - i < 1e-6) {
            applyButton(layer, evs.front());
            evs.erase(evs.begin());
        }
        if (i < g.deathTick) {
            // Diagnostics: where a replayed player first leaves your real path.
            if (g_divergence && g_divergence->tick < 0) {
                if (auto t = tickAt(i)) {
                    for (int k = 0; k < (t->dual ? 2 : 1); ++k) {
                        auto p = playerAt(layer, k);
                        if (!p || !t->players[k].snap) continue;
                        float dx = p->getPositionX() - t->players[k].x, dy = p->getPositionY() - t->players[k].y;
                        if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) {
                            *g_divergence = {i, dx, dy};
                            break;
                        }
                    }
                }
            }
        }

        runTick(layer, real, *ops, evs, i);
        if (g_simDied) return i;
    }
    return std::nullopt;
}

// Which input the result is about.
enum class Kind {
    Click,          // your press + release moved together (a tap, like a cube jump)
    Press,          // only your press moved (the hold gets longer/shorter)
    Release,        // only your release moved (wave, ship, UFO hold...)
    MissedPress,    // you didn't click; a new click was needed
    MissedRelease,  // you were still holding; a release was needed
};

struct Result {
    double ticks = 0.0;   // > 0 late, < 0 early
    Kind kind = Kind::Click;
};

struct Analysis {
    std::optional<Result> result;
    bool farOff = false;   // the replay matched, but nothing nearby would have saved you
    bool releaseCase = false; // the deciding input was a release (wave, ship holds)
    bool cutShort = false;
    std::string failReason;
};

// Narrows down between a value that dies and one that survives.
template <class F>
double refine(double failV, double okV, F&& survives) {
    for (int i = 0; i < kRefineSteps; ++i) {
        double mid = (failV + okV) / 2;
        if (survives(mid)) okV = mid;
        else failV = mid;
    }
    return okV;
}

constexpr double kEps = 1e-3;

// The replay moves the players, which would wipe or scribble over their trails. Give them
// throw-away trails while replaying, then put the real ones back: those are never touched, so
// the wave trail stays on screen exactly as it was.
struct TrailGuard {
    struct Trails {
        PlayerObject* player = nullptr;
        HardStreak* wave = nullptr;
        CCMotionStreak* regular = nullptr;
        CCMotionStreak* ship = nullptr;
        Ref<HardStreak> tempWave;
        Ref<CCMotionStreak> tempRegular, tempShip;
    } trails[2];

    static CCMotionStreak* tempStreak(CCMotionStreak* real) {
        if (!real || !real->getTexture()) return nullptr;
        return CCMotionStreak::create(0.3f, 3.f, 10.f, ccc3(255, 255, 255), real->getTexture());
    }
    explicit TrailGuard(GJBaseGameLayer* layer) {
        for (int k = 0; k < 2; ++k) {
            auto p = playerAt(layer, k);
            if (!p) continue;
            auto& t = trails[k];
            t.player = p;
            t.wave = p->m_waveTrail;
            t.regular = p->m_regularTrail;
            t.ship = p->m_shipStreak;
            if (t.wave) t.tempWave = HardStreak::create();
            t.tempRegular = tempStreak(t.regular);
            t.tempShip = tempStreak(t.ship);
            if (t.tempWave) p->m_waveTrail = t.tempWave;
            if (t.tempRegular) p->m_regularTrail = t.tempRegular;
            if (t.tempShip) p->m_shipStreak = t.tempShip;
        }
    }
    void restore() {
        for (auto& t : trails) {
            if (!t.player) continue;
            t.player->m_waveTrail = t.wave;
            t.player->m_regularTrail = t.regular;
            t.player->m_shipStreak = t.ship;
            t.player = nullptr;
            // Stop anything the replay started on the throw-away trails.
            for (CCNode* n : std::initializer_list<CCNode*>{t.tempWave.data(), t.tempRegular.data(), t.tempShip.data()}) {
                if (!n) continue;
                n->removeFromParentAndCleanup(true);
                n->cleanup();
            }
        }
    }
    ~TrailGuard() { restore(); }
};

// How every sprite of a player looks (cube, ship, robot parts...), to put back after the replay.
struct LookSnap {
    struct Item { Ref<CCNode> node; bool visible; CCPoint pos; float scaleX, scaleY, rotX, rotY; };
    std::vector<Item> items;

    void addOne(CCNode* n) {
        if (!n) return;
        items.push_back({n, n->isVisible(), n->getPosition(), n->getScaleX(), n->getScaleY(), n->getRotationX(), n->getRotationY()});
    }
    void add(CCNode* n) {
        if (!n) return;
        addOne(n);
        for (auto c : CCArrayExt<CCNode*>(n->getChildren())) add(c);
    }
    void read(PlayerObject* p) {
        for (auto c : CCArrayExt<CCNode*>(p->getChildren())) add(c);
    }
    void apply() const {
        for (auto& i : items) {
            i.node->setVisible(i.visible);
            i.node->setPosition(i.pos);
            i.node->setScaleX(i.scaleX);
            i.node->setScaleY(i.scaleY);
            i.node->setRotationX(i.rotX);
            i.node->setRotationY(i.rotY);
        }
    }
};

// Portals and triggers the replay touches can move the camera, zoom it or start a camera
// animation. This keeps the whole level state (which includes all of that) and the layers the
// camera moves, and puts them back, so the replay can't change what you see.
#define CAMERA_FIELDS(X) \
    X(m_cameraFlip) X(m_cameraWidthOffset) X(m_cameraHeightOffset) X(m_cameraUnzoomedHeightOffset) \
    X(m_targetCameraHeightOffset) X(m_calculateTargetHeightOffset) X(m_staticCameraShake) X(m_skipCameraShake) \
    X(m_cameraWidth) X(m_cameraHeight) X(m_cameraUnzoomedX) X(m_halfCameraWidth)

struct CameraSnap {
    GJGameState state;
#define X(f) decltype(GJBaseGameLayer::f) f;
    CAMERA_FIELDS(X)
#undef X
    LookSnap layers;

    explicit CameraSnap(GJBaseGameLayer* l) : state(l->m_gameState) {
#define X(f) f = l->f;
        CAMERA_FIELDS(X)
#undef X
        for (CCNode* n : std::initializer_list<CCNode*>{l->m_objectLayer, l->m_background, l->m_groundLayer,
                                                        l->m_groundLayer2, l->m_middleground})
            layers.addOne(n);
    }
    void apply(GJBaseGameLayer* l) const {
        l->m_gameState = state;
#define X(f) l->f = f;
        CAMERA_FIELDS(X)
#undef X
        layers.apply();
    }
};

// The hooks at the bottom of this file stop the replay from starting effects. This is the safety
// net: anything that still got added to the level during the replay is hidden.
struct NewNodeGuard {
    CCNode* root;
    CCNode* skip[2];
    std::unordered_set<CCNode*> before;

    template <class F>
    void walk(CCNode* n, F&& f) {
        for (auto c : CCArrayExt<CCNode*>(n->getChildren())) {
            if (!c || c == skip[0] || c == skip[1] || typeinfo_cast<GameObject*>(c)) continue;
            // Batch nodes hold the level's thousands of objects, never effects.
            if (f(c) && !typeinfo_cast<CCSpriteBatchNode*>(c)) walk(c, f);
        }
    }
    explicit NewNodeGuard(GJBaseGameLayer* l) : root(l), skip{l->m_player1, l->m_player2} {
        walk(root, [&](CCNode* c) { before.insert(c); return true; });
    }
    void clean() {
        int found = 0;
        walk(root, [&](CCNode* c) {
            if (before.contains(c)) return true;
            ++found;
            // GD reuses particle nodes, so those are emptied instead of hidden.
            if (auto ps = typeinfo_cast<CCParticleSystem*>(c)) { ps->resetSystem(); ps->stopSystem(); }
            else c->setVisible(false);
            return false;
        });
        if (found) log::info("  hid {} leftover effects from the replay", found);
    }
};

// While the replay presses and releases buttons, other mods' button hooks (CPS counters,
// click sounds...) would count those fake clicks. Switch those hooks off for the replay.
struct ButtonHookPause {
    std::vector<Hook*> paused;
    ButtonHookPause() {
        for (auto mod : Loader::get()->getAllMods()) {
            if (mod == Mod::get() || !mod->isLoaded()) continue;
            for (auto hook : mod->getHooks()) {
                if (!hook->isEnabled()) continue;
                auto name = hook->getDisplayName();
                if (name.find("PlayerObject::pushButton") != std::string::npos ||
                    name.find("PlayerObject::releaseButton") != std::string::npos ||
                    name.find("GJBaseGameLayer::handleButton") != std::string::npos ||
                    name.find("GJBaseGameLayer::pushButton") != std::string::npos ||
                    name.find("GJBaseGameLayer::releaseButton") != std::string::npos) {
                    if (hook->disable().isOk()) paused.push_back(hook);
                }
            }
        }
    }
    ~ButtonHookPause() {
        for (auto hook : paused) (void)hook->enable();
    }
};

Analysis analyze(GJBaseGameLayer* layer) {
    Analysis out;
    int death = g.deathTick;
    if (death < 0 || !tickAt(death)) { out.failReason = "no history"; return out; }

    int threshold = settingThreshold();
    int windowTicks = static_cast<int>(std::ceil(threshold * static_cast<double>(kPhysicsTPS) / settingFrameRate()));
    int maxTicks = std::max(windowTicks, kMinSearchTicks);

    auto all = realEvents(std::max(g.baseTick, death - kClickWindow - maxTicks - 2), death);
    double now = death + 1.0;  // end of the tick you died on

    // Duals: normally one click drives both players, so a click is moved or added for
    // both. In 2-player mode each player has their own clicks: only the dead player's count.
    bool dualAtDeath = tickAt(death)->dual;
    bool linked = dualAtDeath && !(layer->m_levelSettings && layer->m_levelSettings->m_twoPlayerMode);
    int mine = linked ? 0 : (dualAtDeath ? g.deathPlayer : 0);

    // Your last press close enough before the death, the release after it,
    // and the release before it.
    std::optional<size_t> press, release, prevRelease;
    for (size_t i = all.size(); i-- > 0;) {
        if (all[i].player == mine && all[i].down && all[i].time >= death - kClickWindow) { press = i; break; }
    }
    if (press) {
        for (size_t i = *press + 1; i < all.size(); ++i)
            if (all[i].player == mine && !all[i].down) { release = i; break; }
        for (size_t i = *press; i-- > 0;)
            if (all[i].player == mine && !all[i].down) { prevRelease = i; break; }
    }
    // The same click on the other player (duals): moved together with it.
    auto withSiblings = [&](std::vector<size_t> idx) {
        if (!linked) return idx;
        size_t n = idx.size();
        for (size_t k = 0; k < n; ++k) {
            auto const& e = all[idx[k]];
            for (size_t j = 0; j < all.size(); ++j) {
                if (all[j].player != e.player && all[j].down == e.down && std::abs(all[j].time - e.time) < 1e-3)
                    idx.push_back(j);
            }
        }
        return idx;
    };
    // Adds an input for the player(s) it belongs to.
    auto addInput = [&](std::vector<Event>& evs, double t, bool down) {
        evs.push_back({t, down, false, mine});
        if (linked) evs.push_back({t, down, false, 1});  // same moment, one click
    };
    // A long hold (dash orb, wave, ship) can start before the window: no press to move,
    // but you can still have let go.
    bool longHold = false;
    if (!press) {
        auto const& held = tickAt(death)->players[mine].holding;
        auto it = held.find(static_cast<int>(PlayerButton::Jump));
        longHold = it != held.end() && it->second;
    }
    bool holdingAtDeath = (press && !release) || longHold;
    // You were holding when you died (wave/ship): letting go is what mattered.
    out.releaseCase = holdingAtDeath;

    double anchor = press ? all[*press].time : death;
    int start = std::max(g.baseTick, static_cast<int>(std::floor(anchor)) - maxTicks - 1);
    start = std::min(start, death - 1);
    if (start < g.baseTick || !tickAt(start)) { out.failReason = "not enough history"; return out; }
    int end = death + kSurviveTicks;

    // Save both players so we can put everything back afterwards.
    struct Saved { PlayerSnap snap; bool dead, visible; CCPoint pos; };
    CameraSnap cameraNow(layer);
    NewNodeGuard newNodes(layer);
    LayerSnap layerNow;
    layerNow.read(layer);
    LookSnap looks[2];
    for (int k = 0; k < 2; ++k)
        if (auto pp = playerAt(layer, k)) looks[k].read(pp);
    std::optional<Saved> saved[2];
    for (int k = 0; k < 2; ++k) {
        auto pp = playerAt(layer, k);
        if (pp) saved[k] = Saved{PlayerSnap::take(pp), pp->m_isDead, pp->isVisible(), pp->getPosition()};
    }

    ButtonHookPause hookPause;
    TrailGuard trailGuard(layer);
    g_simulating = true;
    auto startedAt = std::chrono::steady_clock::now();
    int sims = 0;

    // Find level objects that moved/rotated/toggled during the replay window, and
    // plan where to put them on each tick. Everything else stays as it is.
    std::map<GameObject*, ObjState> liveObjs;  // their state right now, to put back afterwards
    g_objPlan.clear();
    g_objPlanHit.clear();
    for (int i = start; i <= death; ++i) {
        for (auto& s : tickAt(i)->objs) {
            auto [it, inserted] = liveObjs.try_emplace(s.obj, ObjState::read(s.obj));
            (void)inserted;
        }
    }
    std::set<GameObject*> moving;
    for (int i = start; i <= death; ++i) {
        for (auto& s : tickAt(i)->objs)
            if (!s.same(liveObjs[s.obj])) moving.insert(s.obj);
        for (auto& s : tickAt(i)->objsHit) moving.insert(s.obj);
    }
    for (int i = start; i <= death; ++i) {
        for (auto& s : tickAt(i)->objs)
            if (moving.contains(s.obj)) g_objPlan[i].push_back(s);
        for (auto& s : tickAt(i)->objsHit) g_objPlanHit[i].push_back(s);
    }
    // Nothing is recorded past the death, so let moving objects carry on the way they were going.
    if (auto a = tickAt(death - 1), b = tickAt(death); a && b) {
        std::map<GameObject*, ObjState const*> prev;
        for (auto& s : a->objs) if (moving.contains(s.obj)) prev[s.obj] = &s;
        for (auto& s : b->objs) {
            auto it = prev.find(s.obj);
            if (it == prev.end()) continue;
            auto& o = *it->second;
            double dx = s.x - o.x, dy = s.y - o.y;
            float rx = s.rotX - o.rotX, ry = s.rotY - o.rotY;
            if ((dx == 0 && dy == 0 && rx == 0 && ry == 0) || std::abs(dx) > 10 || std::abs(dy) > 10
                || std::abs(rx) > 30 || std::abs(ry) > 30) continue;
            for (int n = 1; n < kSurviveTicks; ++n) {
                auto f = s;
                f.last = ccp(s.x + dx * (n - 1), s.y + dy * (n - 1));
                f.x += dx * n;
                f.y += dy * n;
                f.rotX += rx * n;
                f.rotY += ry * n;
                f.rectDirty = true;
                g_objPlan[death + n].push_back(f);
            }
        }
    }
    std::erase_if(liveObjs, [&](auto const& kv) { return !moving.contains(kv.first); });
    // Same for which orbs are used right now.
    std::map<EnhancedGameObject*, Activation> liveActs;
    for (int i = start; i <= death; ++i) {
        for (auto& a : tickAt(i)->acts) liveActs.try_emplace(a.obj, Activation::read(a.obj));
    }
    auto restoreObjects = [&] {
        for (auto& [o, s] : liveObjs) s.apply();
        for (auto& [o, a] : liveActs) a.apply();
    };

    // Each replay starts from your real saved state one tick before the first input it
    // changes, so everything up to that point is exactly what really happened.
    auto startFor = [&](double firstChange) {
        return std::clamp(static_cast<int>(std::floor(firstChange)) - 1, start, death - 1);
    };
    auto const budget = std::chrono::milliseconds(settingMaxTime());
    auto outOfTime = [&] {
        if (std::chrono::steady_clock::now() - startedAt <= budget) return false;
        out.cutShort = true;
        return true;
    };

    int offPath = 0;  // starts that died on the right tick but not on exactly your path

    // A start tick is trusted only if replaying your REAL inputs from it dies exactly
    // when you did. Untrusted starts are skipped, never guessed.
    std::map<int, bool> trust;
    int trustedCount = 0, untrustedCount = 0;
    std::optional<int> firstBadStart, firstBadDeath;
    Divergence firstBadDiv;
    GameObject* firstBadKiller = nullptr;
    auto trusted = [&](int s) {
        if (auto it = trust.find(s); it != trust.end()) return it->second;
        Divergence div;
        g_divergence = &div;
        auto died = simulate(layer, s, death + 4, all);
        g_divergence = nullptr;
        ++sims;
        bool ok = died && *died == death;
        trust[s] = ok;
        if (ok) {
            ++trustedCount;
            if (div.tick >= 0) ++offPath;
        } else {
            ++untrustedCount;
            if (!firstBadStart) {
                firstBadStart = s;
                firstBadDeath = died ? *died : -1;
                firstBadDiv = div;
                firstBadKiller = g_simKiller;
            }
        }
        return ok;
    };

    // If this start can't be trusted, a slightly earlier one often can.
    auto trustedStart = [&](double firstChange) -> std::optional<int> {
        int s = startFor(firstChange);
        for (int k = 0; k <= 16 && s - k >= start; ++k) {
            if (outOfTime()) return std::nullopt;
            if (trusted(s - k)) return s - k;
        }
        return std::nullopt;
    };

    // Getting past what killed you is what counts. If you then hit something later only because
    // the replay has no more clicks to give, see if one or two more would have carried you on.
    auto survivesFrom = [&](int s, std::vector<Event> evs) {
        for (int extra = 0;; ++extra) {
            sortEvents(evs);
            ++sims;
            auto died = simulate(layer, s, end, evs);
            if (!died) return true;
            if (*died < death + kPastTicks) return false;
            // Heavy level: stop looking for extra clicks rather than freeze the game.
            if (extra >= 2 || std::chrono::steady_clock::now() - startedAt > std::min(budget, std::chrono::milliseconds(400))) return false;
            auto const& held = tickAt(s)->players[mine].holding;
            auto it = held.find(static_cast<int>(PlayerButton::Jump));
            bool down = it != held.end() && it->second;
            double from = now;
            for (auto& e : evs) {
                if (e.player != mine || (e.pre && e.time < s + 1e-9) || e.time < s) continue;
                down = e.down;
                from = std::max(from, e.time + 1.0);
            }
            int bestDeath = *died;
            std::optional<double> bestT;
            for (double t = from; t <= *died; t += 4.0) {
                auto more = evs;
                addInput(more, t, !down);
                sortEvents(more);
                ++sims;
                auto d2 = simulate(layer, s, end, more);
                if (!d2) return true;
                if (*d2 > bestDeath) { bestDeath = *d2; bestT = t; }
            }
            if (!bestT) return false;
            addInput(evs, *bestT, !down);
        }
    };

    // Closest first: quarter ticks for the near misses (some gaps are thinner than a tick), then whole ones.
    auto stepAfter = [&](double d) {
        bool quick = std::chrono::steady_clock::now() - startedAt > std::chrono::milliseconds(150);
        return d < 8.0 && !quick ? d + 0.25 : std::floor(d) + 1.0;
    };

    std::optional<Result> best;
    auto consider = [&](double ticks, Kind kind) {
        if (!best || std::abs(ticks) < std::abs(best->ticks) - 1e-9) best = Result{ticks, kind};
    };
    // How far we still need to search: no point looking past the best fix found so far.
    auto limit = [&]() { return best ? std::abs(best->ticks) : static_cast<double>(maxTicks); };

    double lowT = std::max<double>(start + 1, prevRelease ? all[*prevRelease].time + kEps : start + 1);
    double highT = now - kEps;

    // Moves some of your inputs by the same amount, within [dMin, dMax].
    auto searchMove = [&](std::vector<size_t> idx, double dMin, double dMax, Kind kind) {
        idx = withSiblings(std::move(idx));
        double firstOrig = all[idx.front()].time;
        for (auto i : idx) firstOrig = std::min(firstOrig, all[i].time);
        for (int sign : {-1, 1}) {
            double lastFail = 0.0;  // your real input: you died
            double prev = 0.0;
            for (double d = stepAfter(0); d <= maxTicks; d = stepAfter(d)) {
                double delta = std::clamp(sign * d, dMin, dMax);
                if (std::abs(delta - prev) < 1e-6) break;   // can't move further this way
                prev = delta;
                if (std::abs(lastFail) >= limit()) break;   // already have a closer fix
                if (outOfTime()) return;
                auto from = trustedStart(firstOrig + std::min(0.0, delta));
                if (!from) continue;                        // can't check this one reliably
                int s = *from;
                auto moved = [&](double dd) {
                    auto evs = all;
                    for (auto i : idx) { evs[i].time += dd; evs[i].pre = false; }
                    return survivesFrom(s, std::move(evs));
                };
                if (moved(delta)) {
                    double ok = refine(lastFail, delta, moved);
                    // Needed an earlier input (negative delta) means you were late.
                    consider(-ok, kind);
                    break;
                }
                lastFail = delta;
            }
        }
    };

    // Adds one input somewhere in (lowerT, now), searching back from the death.
    auto searchAdd = [&](double lowerT, Kind kind, std::function<std::vector<Event>(double)> make) {
        double lastFail = now;  // clicking after you died can't save you
        double prevT = now;
        for (double d = stepAfter(0); d <= maxTicks; d = stepAfter(d)) {
            double t = std::max(now - d, lowerT);
            if (prevT - t < 1e-6) break;
            prevT = t;
            if (now - lastFail >= limit()) break;
            if (outOfTime()) return;
            auto from = trustedStart(t);
            if (!from) continue;
            int s = *from;
            auto test = [&](double tt) { return survivesFrom(s, make(tt)); };
            if (test(t)) {
                double ok = refine(lastFail, t, test);
                consider(now - ok, kind);
                break;
            }
            lastFail = t;
        }
    };

    if (press) {
        double tp = all[*press].time;
        if (release) {
            double tr = all[*release].time;
            // Whole tap moved (cube, ball, orbs...).
            searchMove({*press, *release}, lowT - tp, highT - tr, Kind::Click);
            // Only the release moved (wave, ship...).
            searchMove({*release}, tp + kEps - tr, highT - tr, Kind::Release);
            // Only the press moved.
            searchMove({*press}, lowT - tp, tr - kEps - tp, Kind::Press);
        } else {
            // Still holding when you died: move the press, or let go somewhere.
            searchMove({*press}, lowT - tp, highT - tp, Kind::Press);
            searchAdd(tp + kEps, Kind::MissedRelease, [&](double t) {
                auto evs = all;
                addInput(evs, t, false);
                return evs;
            });
        }
    }

    if (longHold) {
        searchAdd(start + 1, Kind::MissedRelease, [&](double t) {
            auto evs = all;
            addInput(evs, t, false);
            return evs;
        });
    }

    if (!holdingAtDeath) {
        double lastT = all.empty() ? start + 1 : std::max<double>(start + 1, all.back().time + kEps);
        // A missed tap...
        searchAdd(lastT, Kind::MissedPress, [&](double t) {
            auto evs = all;
            addInput(evs, t, true);
            addInput(evs, t + 1.0, false);
            return evs;
        });
        // ...or a missed hold (wave, ship).
        searchAdd(lastT, Kind::MissedPress, [&](double t) {
            auto evs = all;
            addInput(evs, t, true);
            return evs;
        });
    }

    out.result = best;
    if (!out.result) {
        if (out.cutShort) {
            out.failReason = "level is too heavy, ran out of time";
        } else if (trustedCount == 0) {
            out.failReason = firstBadDeath && *firstBadDeath >= 0
                ? fmt::format("replay died {} ticks off", *firstBadDeath - death)
                : std::string("replay survived");
        } else {
            out.farOff = true;
            out.failReason = "no input within the search saves it";
        }
    }

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startedAt).count();
    log::info("death tick {} | window {}..{} | press {} release {} | tick before death [{}] death tick [{}] | starts trusted {} untrusted {} off path {} | {} replays in {} ms",
        death, start, death,
        press ? fmt::format("{:.3f}", all[*press].time) : std::string("none"),
        release ? fmt::format("{:.3f}", all[*release].time) : std::string("none"),
        opsString(death - 1), opsString(death), trustedCount, untrustedCount, offPath, sims, ms);
    auto objDesc = [](GameObject* o) {
        return o ? fmt::format("id {} type {} at ({:.1f}, {:.1f})", o->m_objectID, static_cast<int>(o->m_objectType),
                               o->m_positionX, o->m_positionY)
                 : std::string("none");
    };
    if (firstBadStart) {
        log::info("  first untrusted start {}: replay {} | path differs from tick {} (dx {:.2f} dy {:.2f}) | moving objects {} | real killer {} | replay killer {}",
            *firstBadStart, *firstBadDeath >= 0 ? fmt::format("died at {}", *firstBadDeath) : std::string("survived"),
            firstBadDiv.tick, firstBadDiv.dx, firstBadDiv.dy, moving.size(), objDesc(g.killer), objDesc(firstBadKiller));
    }
    g_simulating = false;
    g_simDied = false;
    restoreObjects();
    g_objPlan.clear();
    g_objPlanHit.clear();

    // Put both players back exactly as they were.
    layerNow.apply(layer);
    for (int k = 0; k < 2; ++k) {
        auto pp = playerAt(layer, k);
        if (!pp || !saved[k]) continue;
        saved[k]->snap.load(pp);
        pp->m_isDead = saved[k]->dead;
        pp->setPosition(saved[k]->pos);
        pp->setVisible(saved[k]->visible);
        looks[k].apply();
    }
    cameraNow.apply(layer);  // last: everything above can touch the level's state
    trailGuard.restore();
    newNodes.clean();

    return out;
}

// ---------- UI ----------

void fadeChildren(CCNode* node, float fadeIn, float hold, float fadeOut) {
    for (auto child : CCArrayExt<CCNode*>(node->getChildren())) {
        if (auto rgba = typeinfo_cast<CCRGBAProtocol*>(child)) {
            GLubyte target = rgba->getOpacity();
            rgba->setOpacity(0);
            child->runAction(CCSequence::create(
                CCFadeTo::create(fadeIn, target),
                CCDelayTime::create(hold),
                CCFadeTo::create(fadeOut, 0),
                nullptr
            ));
        }
    }
}

void showPanel(PlayLayer* layer, std::string const& title, std::string const& subtitle,
               ccColor3B accent, std::optional<int> meterPos) {
    layer->removeChildByTag(kPopupTag);

    int threshold = settingThreshold();

    auto root = CCNode::create();
    root->setTag(kPopupTag);
    root->setID("frames-off-popup"_spr);

    auto label = CCLabelBMFont::create(title.c_str(), "bigFont.fnt");
    label->setScale(0.6f);
    label->setColor(accent);

    auto sub = CCLabelBMFont::create(subtitle.c_str(), "chatFont.fnt");
    sub->setScale(0.55f);
    sub->setColor({200, 200, 200});

    bool meter = meterPos && settingShowMeter();
    float cell = 8.f, gap = 3.f;
    int cells = threshold * 2 + 1;
    float meterW = cells * cell + (cells - 1) * gap;

    float width = std::max({label->getScaledContentSize().width, sub->getScaledContentSize().width,
                            meter ? meterW : 0.f}) + 28.f;
    float height = meter ? 66.f : 50.f;

    auto bg = CCScale9Sprite::create("square02_001.png", {0, 0, 80, 80});
    bg->setContentSize({width, height});
    bg->setColor({0, 0, 0});
    bg->setOpacity(140);
    root->addChild(bg);

    float top = height / 2;
    label->setPosition({0, top - 16.f});
    root->addChild(label);
    sub->setPosition({0, top - 31.f});
    root->addChild(sub);

    if (meter) {
        // Middle box: where you clicked. Colored box: the closest click that would have worked.
        int hit = std::clamp(*meterPos, -threshold, threshold) + threshold;
        float startX = -meterW / 2 + cell / 2;
        float y = top - 50.f;
        for (int i = 0; i < cells; ++i) {
            ccColor4B col = {255, 255, 255, 45};
            if (i == threshold) col = {255, 255, 255, 170};
            if (i == hit) col = {accent.r, accent.g, accent.b, 255};
            float size = (i == hit) ? cell + 2.f : cell;
            auto box = CCLayerColor::create(col, size, size);
            box->ignoreAnchorPointForPosition(false);
            box->setAnchorPoint({0.5f, 0.5f});
            box->setPosition({startX + i * (cell + gap), y});
            root->addChild(box);
        }
    }

    auto win = CCDirector::get()->getWinSize();
    root->setPosition({win.width / 2, win.height - 55.f});
    root->setZOrder(1000);
    layer->addChild(root);

    float hold = settingHoldTime();
    fadeChildren(root, 0.12f, hold, 0.3f);

    float scale = settingPopupScale();
    root->setScale(0.85f * scale);
    root->runAction(CCSequence::create(
        CCEaseBackOut::create(CCScaleTo::create(0.2f, scale)),
        CCDelayTime::create(hold + 0.25f),
        CCRemoveSelf::create(),
        nullptr
    ));
}

constexpr ccColor3B kFarOffColor = {255, 80, 90};  // red: a real miss, not the grey "can't measure"

void showFarOff(PlayLayer* layer, bool release) {
    if (!settingShowFarOff()) { log::info("no popup: \"very far off\" is hidden in settings"); return; }
    showPanel(layer, "very far off",
        release ? "no release close by would have saved it" : "no click close by would have saved it",
        kFarOffColor, std::nullopt);
}

void showResult(PlayLayer* layer, Result const& r, bool cutShort) {
    double frames = std::abs(r.ticks) * settingFrameRate() / static_cast<double>(kPhysicsTPS);
    bool late = r.ticks > 0;
    bool isRelease = r.kind == Kind::Release || r.kind == Kind::MissedRelease;
    // GD runs 240 physics ticks a second, so this doesn't depend on the frames per second setting.
    double ms = std::abs(r.ticks) * 1000.0 / kPhysicsTPS;
    std::string amount = settingMilliseconds() ? fmt::format("{:.1f} ms {}", ms, late ? "late" : "early")
                                               : fmt::format("{:.2f} frames {}", frames, late ? "late" : "early");
    std::string input = isRelease ? "release" : "click";
    if (cutShort) amount = "about " + amount;

    // Bigger miss than your frame window.
    if (frames > settingThreshold()) {
        if (!settingShowFarOff()) { log::info("no popup: \"very far off\" is hidden in settings"); return; }
        showPanel(layer, "very far off",
            fmt::format("closest {} that would have saved it: {}", input, amount), kFarOffColor, std::nullopt);
        return;
    }

    ccColor3B accent = late ? ccColor3B{255, 160, 70} : ccColor3B{110, 200, 255};
    std::string sub = fmt::format("closest {} that would have saved it", input);
    if (r.kind == Kind::MissedPress) sub += " (you didn't click)";
    if (r.kind == Kind::MissedRelease) sub += " (you didn't let go)";
    // The meter shows where the working click was compared to yours (the middle box).
    int boxes = std::max(1, static_cast<int>(std::lround(frames)));
    showPanel(layer, amount, sub, accent, late ? -boxes : boxes);
}

void showAchievement(PlayLayer* layer, progress::Achievement const& a) {
    layer->removeChildByTag(kAchievementTag);

    ccColor3B accent = {120, 255, 140};
    if (a.tries >= 100) accent = {110, 220, 255};
    if (a.tries >= 500) accent = {215, 140, 255};
    if (a.beaten()) accent = {255, 215, 80};

    auto root = CCNode::create();
    root->setTag(kAchievementTag);
    root->setID("achievement-popup"_spr);

    auto title = CCLabelBMFont::create(
        fmt::format("{}: {}", progress::rank(a), progress::range(a.from, a.to)).c_str(), "bigFont.fnt");
    title->setScale(0.55f);
    title->setColor(accent);

    auto sub = CCLabelBMFont::create(progress::describe(a).c_str(), "chatFont.fnt");
    sub->setScale(0.6f);
    sub->setColor({220, 220, 220});

    float width = std::max(title->getScaledContentSize().width, sub->getScaledContentSize().width) + 32.f;
    auto bg = CCScale9Sprite::create("square02_001.png", {0, 0, 80, 80});
    bg->setContentSize({width, 50.f});
    bg->setColor({0, 0, 0});
    bg->setOpacity(170);
    root->addChild(bg);
    title->setPosition({0, 9.f});
    root->addChild(title);
    sub->setPosition({0, -11.f});
    root->addChild(sub);

    auto win = CCDirector::get()->getWinSize();
    root->setPosition({win.width / 2, 60.f});
    root->setZOrder(1001);
    layer->addChild(root);

    constexpr float hold = 3.f;
    fadeChildren(root, 0.15f, hold, 0.4f);
    float scale = std::min(settingPopupScale(), (win.width - 20.f) / width);
    root->setScale(0.7f * scale);
    root->runAction(CCSequence::create(
        CCEaseBackOut::create(CCScaleTo::create(0.3f, scale)),
        CCDelayTime::create(hold + 0.3f),
        CCRemoveSelf::create(),
        nullptr
    ));
    FMODAudioEngine::sharedEngine()->playEffect("achievement_01.ogg");
}

// ---------- Achievements ----------

progress::Level g_level;
std::string g_levelKey;

std::string levelKey(GJGameLevel* level) {
    int id = level->m_levelID.value();
    if (id > 0) return fmt::format("id-{}", id);
    return "local-" + std::string(level->m_levelName);
}

int readInt(matjson::Value const& v, std::string_view key) {
    return static_cast<int>(v[key].asInt().unwrapOr(0));
}

progress::Level readLevel(matjson::Value const& v) {
    progress::Level level;
    level.name = v["name"].asString().unwrapOr("");
    if (v["starts"].isArray()) {
        for (auto const& s : v["starts"])
            level.starts[std::clamp(readInt(s, "from"), 0, 100)] = {std::clamp(readInt(s, "best"), 0, 100), std::max(0, readInt(s, "tries"))};
    }
    if (v["earned"].isArray()) {
        for (auto const& a : v["earned"])
            level.earned.push_back({readInt(a, "from"), readInt(a, "to"), readInt(a, "held"), readInt(a, "tries"), a["time"].asInt().unwrapOr(0)});
    }
    return level;
}

matjson::Value writeLevel(progress::Level const& level) {
    auto starts = matjson::Value::array();
    for (auto const& [from, s] : level.starts)
        starts.push(matjson::makeObject({{"from", from}, {"best", s.best}, {"tries", s.tries}}));
    auto earned = matjson::Value::array();
    for (auto const& a : level.earned)
        earned.push(matjson::makeObject({{"from", a.from}, {"to", a.to}, {"held", a.held}, {"tries", a.tries}, {"time", a.time}}));
    return matjson::makeObject({{"name", level.name}, {"starts", starts}, {"earned", earned}});
}

void openLevel(GJGameLevel* level) {
    g_levelKey = levelKey(level);
    auto all = Mod::get()->getSavedValue<matjson::Value>("progress", matjson::Value::object());
    g_level = all.contains(g_levelKey) ? readLevel(all[g_levelKey]) : progress::Level{};
    g_level.name = level->m_levelName;
    progress::seed(g_level, level->m_normalPercent.value());
}

void storeLevel() {
    if (g_levelKey.empty() || g_level.starts.empty()) return;
    auto all = Mod::get()->getSavedValue<matjson::Value>("progress", matjson::Value::object());
    if (!all.isObject()) all = matjson::Value::object();
    all[g_levelKey] = writeLevel(g_level);
    Mod::get()->setSavedValue("progress", all);
}

void saveToDisk() {
    storeLevel();
    if (auto r = Mod::get()->saveData(); r.isErr()) log::warn("couldn't save achievements: {}", r.unwrapErr());
}

void endRun(PlayLayer* layer, float percent) {
    if (g.runEnded) return;
    g.runEnded = true;
    if (!settingAchievements() || layer->m_isPracticeMode || layer->m_isPlatformer || g.runTicks == 0) return;
    if (g.noclipped) {
        log::info("run not counted for achievements: noclip");
        return;
    }
    auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    auto earned = progress::finishRun(g_level, static_cast<int>(g.startPercent), static_cast<int>(percent), settingAchievementTries(), now);
    storeLevel();
    if (!earned) return;
    log::info("achievement: {} {} ({})", progress::rank(*earned), progress::range(earned->from, earned->to), progress::describe(*earned));
    showAchievement(layer, *earned);
    saveToDisk();
}

std::string achievementsText() {
    std::string text;
    auto walls = progress::walls(g_level, settingAchievementTries());
    if (!walls.empty()) {
        text += "### Stuck right now\n\n";
        for (auto const& w : walls)
            text += fmt::format("- <cr>{}</c> for {} tries\n", progress::range(w.from, w.at), w.tries);
        text += "\n";
    }
    text += fmt::format("### Earned: {}\n\n", g_level.earned.size());
    if (g_level.earned.empty())
        text += fmt::format("Nothing yet. Die at the same spot {} times, then get past it.\n", settingAchievementTries());
    size_t shown = 0;
    for (auto it = g_level.earned.rbegin(); it != g_level.earned.rend() && shown < kListedAchievements; ++it, ++shown)
        text += fmt::format("- <cg>{}</c> {}: {}\n", progress::range(it->from, it->to), progress::rank(*it), progress::describe(*it));
    return text;
}

} // namespace

// ---------- Hooks ----------

class $modify(FCBaseLayer, GJBaseGameLayer) {
    // Run before other mods (Mega Hack, Eclipse, Click Between Frames...) so we always see the call.
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::processCommands", Priority::First);
        (void)self.setHookPriority("GJBaseGameLayer::checkCollisions", Priority::First);
        (void)self.setHookPriority("GJBaseGameLayer::update", Priority::First);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        bool track = !g_simulating && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this && m_player1
            && !m_player1->m_isDead && !(m_gameState.m_isDualMode && m_player2 && m_player2->m_isDead) && !m_isPlatformer;
        bool inRun = track && !g.runEnded;
        track = inRun && g.measure;
        if (track) {
            g.ticks.emplace_back();
            ++g.tickCount;
            while (static_cast<int>(g.ticks.size()) > kMaxTicks) {
                g.ticks.pop_front();
                ++g.baseTick;
            }
            g.recording = true;
            g.inCommands = true;
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g.inCommands = false;

        // Where the run started. The first few ticks, in case GD updates the percent a step late.
        if (inRun && !g.runEnded && g.runTicks < 4) {
            ++g.runTicks;
            g.startPercent = PlayLayer::get()->getCurrentPercent();
        }

        // Snapshot after the command step: exactly the state the player physics starts from
        // this tick, with the level objects where this tick's triggers put them.
        if (track && !g.ticks.empty() && m_player1) {
            auto& t = g.ticks.back();
            t.players[0] = PlayerSnap::take(m_player1);
            t.dual = m_gameState.m_isDualMode && m_player2;
            if (t.dual) t.players[1] = PlayerSnap::take(m_player2);
            t.layer.read(this);
            noteOutside(this);
            t.outsideBefore = static_cast<int>(t.outside.size());
        }
    }

    void shakeCamera(float duration, float strength, float interval) {
        if (!g_simulating) GJBaseGameLayer::shakeCamera(duration, strength, interval);
    }

    // Nothing the replay touches may show, play, collect or trigger anything.
    void lightningFlash(CCPoint from, CCPoint to, ccColor3B color, float lineWidth, float duration, int displacement, bool flash, float opacity) {
        if (!g_simulating) GJBaseGameLayer::lightningFlash(from, to, color, lineWidth, duration, displacement, flash, opacity);
    }
    void gameEventTriggered(GJGameEvent event, int material, int playerID) {
        if (!g_simulating) GJBaseGameLayer::gameEventTriggered(event, material, playerID);
    }
    void pickupItem(EffectGameObject* object) {
        if (!g_simulating) GJBaseGameLayer::pickupItem(object);
    }
    void spawnGroup(int group, bool ordered, double delay, std::vector<int> const& remapKeys, int triggerID, int controlID) {
        if (!g_simulating) GJBaseGameLayer::spawnGroup(group, ordered, delay, remapKeys, triggerID, controlID);
    }
    void toggleGroup(int id, bool activate) {
        if (!g_simulating) GJBaseGameLayer::toggleGroup(id, activate);
    }
    void spawnParticleTrigger(int particleID, CCPoint position, float rotation, float scale) {
        if (!g_simulating) GJBaseGameLayer::spawnParticleTrigger(particleID, position, rotation, scale);
    }

    int checkCollisions(PlayerObject* player, float dt, bool ignoreDamage) {
        return recordOp(player, Op{OpType::Collide, dt, ignoreDamage}, [&] {
            return GJBaseGameLayer::checkCollisions(player, dt, ignoreDamage);
        });
    }

    void update(float dt) {
        // Run the replay once, on the frame after you die (never inside GD's own physics step).
        if (g.pending && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) {
            g.pending = false;
            auto pl = static_cast<PlayLayer*>(static_cast<GJBaseGameLayer*>(this));
            auto dead = playerAt(this, g.deathPlayer);
            float percentAtDeath = pl->getCurrentPercent();
            if (!dead || !dead->m_isDead) {
                log::info("no popup: the player was already alive again");
            } else if (!settingEnabled()) {
                log::info("no popup: turned off in settings");
            } else if (percentAtDeath < settingMinPercent()) {
                log::info("no popup: died at {:.2f}%, setting is {:.2f}%", percentAtDeath, settingMinPercent());
            } else if (percentAtDeath - g.startPercent < settingMinRun()) {
                log::info("no popup: run {:.2f}% to {:.2f}% is shorter than {:.2f}%", g.startPercent, percentAtDeath, settingMinRun());
            } else {
                auto a = analyze(this);
                if (a.result) {
                    log::info("result: {:.3f} ticks {} (kind {})", std::abs(a.result->ticks),
                        a.result->ticks > 0 ? "late" : "early", static_cast<int>(a.result->kind));
                    showResult(pl, *a.result, a.cutShort);
                } else if (a.farOff) {
                    log::info("very far off ({})", a.failReason);
                    showFarOff(pl, a.releaseCase);
                } else {
                    log::info("can't measure: {}", a.failReason);
                    if (settingDebug())
                        showPanel(pl, "can't measure", a.failReason, {170, 170, 170}, std::nullopt);
                }
            }
        }
        GJBaseGameLayer::update(dt);
    }
};

class $modify(FCPlayer, PlayerObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayerObject::update", Priority::First);
        (void)self.setHookPriority("PlayerObject::postCollision", Priority::First);
        (void)self.setHookPriority("PlayerObject::updateRotation", Priority::First);
        (void)self.setHookPriority("PlayerObject::pushButton", Priority::First);
        (void)self.setHookPriority("PlayerObject::releaseButton", Priority::First);
    }

    void update(float dt) {
        recordOp(this, Op{OpType::Update, dt}, [&] { PlayerObject::update(dt); });
    }

    void postCollision(float dt, bool betweenSteps) {
        recordOp(this, Op{OpType::PostCollision, dt, betweenSteps}, [&] { PlayerObject::postCollision(dt, betweenSteps); });
    }

    void updateRotation(float dt) {
        recordOp(this, Op{OpType::Rotate, dt}, [&] { PlayerObject::updateRotation(dt); });
    }

    bool pushButton(PlayerButton button) {
        if (button != PlayerButton::Jump) return PlayerObject::pushButton(button);
        return recordButton(this, true, [&] { return PlayerObject::pushButton(button); });
    }

    bool releaseButton(PlayerButton button) {
        if (button != PlayerButton::Jump) return PlayerObject::releaseButton(button);
        return recordButton(this, false, [&] { return PlayerObject::releaseButton(button); });
    }
};

class $modify(FCPlayerEffects, PlayerObject) {
    void playBumpEffect(int objectType, GameObject* object) {
        if (!g_simulating) PlayerObject::playBumpEffect(objectType, object);
    }
    void playSpawnEffect() { if (!g_simulating) PlayerObject::playSpawnEffect(); }
    void playSpiderDashEffect(CCPoint from, CCPoint to) {
        if (!g_simulating) PlayerObject::playSpiderDashEffect(from, to);
    }
    void spawnCircle() { if (!g_simulating) PlayerObject::spawnCircle(); }
    void spawnDualCircle() { if (!g_simulating) PlayerObject::spawnDualCircle(); }
    void spawnPortalCircle(ccColor3B color, float startRadius) {
        if (!g_simulating) PlayerObject::spawnPortalCircle(color, startRadius);
    }
    void spawnScaleCircle() { if (!g_simulating) PlayerObject::spawnScaleCircle(); }
};

class $modify(FCObjectEffects, GameObject) {
    void playShineEffect() { if (!g_simulating) GameObject::playShineEffect(); }
    void playDestroyObjectAnim(GJBaseGameLayer* layer) {
        if (!g_simulating) GameObject::playDestroyObjectAnim(layer);
    }
};

class $modify(FCRingEffects, RingObject) {
    void spawnCircle() { if (!g_simulating) RingObject::spawnCircle(); }
};

class $modify(FCTriggers, EffectGameObject) {
    // The only touch triggers that change how the player moves. The rest (colours, pulses,
    // moves, sounds, items...) would only leave a mess behind.
    static bool movesPlayer(int id) {
        switch (id) {
            case 200: case 201: case 202: case 203: case 1334:  // speed portals
            case 1917: case 1932: case 1935: case 2066: case 2899: case 2900: case 3022:
                return true;  // reverse, player control, time warp, gravity, options, rotate, teleport
            default:
                return false;
        }
    }
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (g_simulating && !movesPlayer(m_objectID)) return;
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
    void playTriggerEffect() { if (!g_simulating) EffectGameObject::playTriggerEffect(); }
};

class $modify(FCSounds, FMODAudioEngine) {
    int playEffect(std::string path) {
        return g_simulating ? 0 : FMODAudioEngine::playEffect(path);
    }
    int playEffect(std::string path, float speed, float unknown, float volume) {
        return g_simulating ? 0 : FMODAudioEngine::playEffect(path, speed, unknown, volume);
    }
};

class $modify(FCPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", Priority::First);
        (void)self.setHookPriority("PlayLayer::resetLevel", Priority::First);
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        resetHistory();
        openLevel(level);
        return PlayLayer::init(level, dontCreateObjects);
    }

    void onQuit() {
        saveToDisk();
        g_levelKey.clear();
        resetHistory();
        PlayLayer::onQuit();
    }

    void resetLevel() {
        resetHistory();
        PlayLayer::resetLevel();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // During a replay, a death just means "this click doesn't work".
        if (g_simulating) {
            if ((player == m_player1 || player == m_player2) && object != m_anticheatSpike) {
                // You really went through this one (noclip), so the replay does too.
                for (int t = g_simTick - 2; t <= g_simTick + 2; ++t)
                    if (g.survived.contains({t, object})) return;
                g_simDied = true;
                g_simKiller = object;
            }
            return;
        }

        bool wasDead = player && player->m_isDead;
        float percent = getCurrentPercent();
        PlayLayer::destroyPlayer(player, object);

        if (object == m_anticheatSpike) return;
        int who = playerIndex(player);
        if (who < 0 || wasDead) return;
        if (!player->m_isDead) {
            // Noclip, or another mod cancelled the death.
            g.noclipped = true;
            if (g.recording) g.survived.insert({g.tickCount - 1, object});
            if (!g.loggedSkip) log::info("no popup: something hit you but the player didn't die");
            g.loggedSkip = true;
            return;
        }
        endRun(this, percent);
        if (!g.recording || m_isPlatformer) {
            log::info("death ignored: recording={} platformer={} ticks={}", g.recording, m_isPlatformer, g.tickCount);
            return;
        }

        g.deathTick = g.tickCount - 1;
        g.deathPlayer = who;
        g.killer = object;
        g.recording = false;
        g.pending = true;
    }

    void levelComplete() {
        g.recording = false;
        endRun(this, 100.f);
        PlayLayer::levelComplete();
    }
};

class $modify(FCPauseLayer, PauseLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriorityAfterPost("PauseLayer::customSetup", "geode.node-ids");
    }

    void customSetup() {
        PauseLayer::customSetup();
        auto pl = PlayLayer::get();
        if (!pl || pl->m_isPlatformer || !settingAchievements()) return;

        CCNode* sprite = CCSprite::createWithSpriteFrameName("GJ_achBtn_001.png");
        if (sprite) sprite->setScale(0.6f);
        else sprite = ButtonSprite::create("Walls");
        auto button = CCMenuItemExt::createSpriteExtra(sprite, [](CCMenuItemSpriteExtra*) {
            MDPopup::create("Achievements", achievementsText(), "OK")->show();
        });
        button->setID("achievements-button"_spr);

        if (auto menu = getChildByIDRecursive("left-button-menu")) {
            menu->addChild(button);
            menu->updateLayout();
            return;
        }
        auto menu = CCMenu::create();
        menu->setID("achievements-menu"_spr);
        menu->setPosition({28.f, CCDirector::get()->getWinSize().height / 2});
        menu->addChild(button);
        addChild(menu, 10);
    }
};
