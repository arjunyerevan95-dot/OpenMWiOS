#import "openmw_ios_touch_controls.h"

#include <components/debug/debuglog.hpp>
#import "openmw_ios_touch_state.hpp"
#import "openmw_ios_touch_icons.hpp"
#import "openmw_ios_touch_model.hpp"
#import "openmw_ios_use_gesture.hpp"
#import "openmw_ios_parry_gesture.hpp"
#import "openmw_ios_touch_targets.hpp"
#include <mutex>
#include <atomic>
#include "framewarp.hpp"

namespace FW = OpenMWIOS::FrameWarp;

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <SDL.h>
#include <SDL_syswm.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

namespace OpenMWIOS::Touch
{
    namespace { std::atomic<std::uint32_t> sGeneration{1}; std::mutex sHudMutex; HudTargets sHudTargets; TargetRect sMenuSafeArea{0, 0, 1, 1}; }
    TargetRect menuSafeArea() { std::lock_guard<std::mutex> lock(sHudMutex); return sMenuSafeArea; }
    std::uint32_t inputGeneration() { return sGeneration.load(); }
    void invalidateInput() { ++sGeneration; ++FW::epoch; }
    void publishHudTargets(HudTargets targets)
    { std::lock_guard<std::mutex> lock(sHudMutex); targets.generation = inputGeneration(); sHudTargets = targets; }
    HudTargets hudTargets()
    {
        std::lock_guard<std::mutex> lock(sHudMutex);
        return sHudTargets.generation == inputGeneration() ? sHudTargets : HudTargets{};
    }
}

namespace
{
    using OpenMWIOS::Touch::Action;
    using OpenMWIOS::Touch::Binding;
    using OpenMWIOS::Touch::ControlProfile;
    using OpenMWIOS::Touch::Layout;
    using OpenMWIOS::Touch::Role;

    constexpr CGFloat TouchOverlayTag = 0x4f4d5754; // OMWT
    constexpr float MovementDeadZone = 0.2f;
    constexpr float LookSensitivity = 1.25f;
    constexpr int DiagnosticBudget = 48;
    NSString* const TouchProfileDefaultsKey = @"OpenMWIOSTouchProfileV1";

    std::uintptr_t touchId(UITouch* touch)
    {
        return reinterpret_cast<std::uintptr_t>((__bridge void*)touch);
    }

    int controllerButtonForAction(Action action)
    {
        switch (action)
        {
            case Action::Parry:
                return SDL_CONTROLLER_BUTTON_DPAD_DOWN;
            case Action::Activate:
                return SDL_CONTROLLER_BUTTON_A;
            case Action::ReadyWeapon:
                return SDL_CONTROLLER_BUTTON_X;
            case Action::ReadyMagic:
                return SDL_CONTROLLER_BUTTON_Y;
            case Action::Inventory:
                return SDL_CONTROLLER_BUTTON_B;
            case Action::Pause:
                return SDL_CONTROLLER_BUTTON_START;
            case Action::Sneak:
                return SDL_CONTROLLER_BUTTON_LEFTSTICK;
            case Action::Journal:
                return SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
            case Action::TogglePOV:
            case Action::QuickSave:
            case Action::Wait:
            case Action::Attack:
            case Action::Jump:
                return -1;
        }
        return -1;
    }

    int controllerAxisForAction(Action action)
    {
        switch (action)
        {
            case Action::Attack:
                return SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
            case Action::Jump:
                return SDL_CONTROLLER_AXIS_TRIGGERLEFT;
            default:
                return -1;
        }
    }

    SDL_Scancode fallbackScancodeForAction(Action action)
    {
        switch (action)
        {
            case Action::Activate:
                return SDL_SCANCODE_SPACE;
            case Action::Jump:
                return SDL_SCANCODE_E;
            case Action::ReadyWeapon:
                return SDL_SCANCODE_F;
            case Action::ReadyMagic:
                return SDL_SCANCODE_R;
            case Action::Pause:
                return SDL_SCANCODE_ESCAPE;
            case Action::Sneak:
                return SDL_SCANCODE_LCTRL;
            case Action::Journal:
                return SDL_SCANCODE_J;
            case Action::TogglePOV:
                return SDL_SCANCODE_TAB;
            case Action::QuickSave:
                return SDL_SCANCODE_F5;
            case Action::Wait:
                return SDL_SCANCODE_T;
            case Action::Attack:
            case Action::Parry:
            case Action::Inventory:
                return SDL_SCANCODE_UNKNOWN;
        }
        return SDL_SCANCODE_UNKNOWN;
    }

    NSString* labelForAction(Action action)
    {
        switch (action)
        {
            case Action::Activate:
                return @"USE";
            case Action::Parry:
                return @"PARRY";
            case Action::Attack:
                return @"ATK";
            case Action::Jump:
                return @"JMP";
            case Action::ReadyWeapon:
                return @"WPN";
            case Action::ReadyMagic:
                return @"MAG";
            case Action::Inventory:
                return @"INV";
            case Action::Pause:
                return @"MENU";
            case Action::Sneak:
                return @"SNK";
            case Action::Journal:
                return @"JRN";
            case Action::TogglePOV:
                return @"POV";
            case Action::QuickSave:
                return @"SAVE";
            case Action::Wait:
                return @"WAIT";
        }
        return @"?";
    }

    UIImage* imageForAction(Action action)
    {
        static std::array<UIImage*, OpenMWIOS::Touch::ActionCount> images;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            using namespace OpenMWIOS::Touch::Icons;
            const auto png = [](const char* encoded) {
                NSString* string = [NSString stringWithUTF8String:encoded];
                NSData* data = [[NSData alloc] initWithBase64EncodedString:string options:0];
                // This Objective-C++ source is compiled without ARC. The process-lifetime
                // icon cache must own each image after the surrounding autorelease pool drains.
                UIImage* image = [[UIImage alloc] initWithData:data];
                [data release];
                return image;
            };
            images[static_cast<std::size_t>(Action::Pause)] = png(icon1);
            images[static_cast<std::size_t>(Action::Attack)] = png(icon2);
            images[static_cast<std::size_t>(Action::Inventory)] = png(icon3);
            images[static_cast<std::size_t>(Action::Jump)] = png(icon4);
            images[static_cast<std::size_t>(Action::Activate)] = png(icon6);
            images[static_cast<std::size_t>(Action::ReadyWeapon)] = png(icon7);
            images[static_cast<std::size_t>(Action::ReadyMagic)] = png(icon8);
            images[static_cast<std::size_t>(Action::Sneak)] = png(icon9);
            images[static_cast<std::size_t>(Action::Journal)] = png(journalIcon);
            images[static_cast<std::size_t>(Action::TogglePOV)] = png(thirdPersonIcon);
            images[static_cast<std::size_t>(Action::QuickSave)] = png(saveIcon);
            images[static_cast<std::size_t>(Action::Wait)] = png(waitIcon);
        });
        return images[static_cast<std::size_t>(action)];
    }

    Uint32 sWindowId = 0;
    bool sTouchEnabled = false;
    bool sGameplayMode = false;
    std::atomic<bool> sWeaponReady{false};

    void openmw_ios_log(const char* milestone, const char* detail)
    {
        Log(Debug::Info) << "Touch: " << milestone << "; " << detail;
    }

    SDL_Window* currentSDLWindow()
    {
        return SDL_GetWindowFromID(sWindowId);
    }

    Uint32 currentSDLWindowId()
    {
        SDL_Window* window = currentSDLWindow();
        return window ? SDL_GetWindowID(window) : 0;
    }

    void pushKey(SDL_Scancode scancode, bool down)
    {
        if (scancode == SDL_SCANCODE_UNKNOWN)
            return;
        SDL_Event event{};
        event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
        event.key.timestamp = SDL_GetTicks();
        event.key.windowID = currentSDLWindowId();
        event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
        event.key.repeat = 0;
        event.key.keysym.scancode = scancode;
        event.key.keysym.sym = SDL_GetKeyFromScancode(scancode);
        event.key.keysym.mod = KMOD_NONE;
        SDL_PushEvent(&event);
    }

    void pushRelativeMouse(float dx, float dy)
    {
        const int xrel = static_cast<int>(std::lround(dx * LookSensitivity));
        const int yrel = static_cast<int>(std::lround(dy * LookSensitivity));
        if (xrel == 0 && yrel == 0)
            return;

        int x = 0;
        int y = 0;
        SDL_GetMouseState(&x, &y);
        SDL_Event event{};
        event.type = SDL_MOUSEMOTION;
        event.motion.timestamp = SDL_GetTicks();
        event.motion.windowID = currentSDLWindowId();
        event.motion.which = 0;
        event.motion.state = 0;
        event.motion.x = x;
        event.motion.y = y;
        event.motion.xrel = xrel;
        event.motion.yrel = yrel;
        SDL_PushEvent(&event);
    }

    void pushMenuFinger(Uint32 type, std::uint64_t token, CGPoint point, CGSize view, bool cancelled = false)
    {
        if (view.width <= 0 || view.height <= 0) return;
        SDL_Event event{};
        event.type = type;
        event.tfinger.timestamp = SDL_GetTicks();
        event.tfinger.windowID = currentSDLWindowId();
        event.tfinger.touchId = OpenMWIOS::Touch::MenuDevice;
        event.tfinger.fingerId = static_cast<SDL_FingerID>(token);
        event.tfinger.x = point.x / view.width; event.tfinger.y = point.y / view.height;
        // Synthetic-event protocol: normalized position plus UIKit dimensions in points.
        event.tfinger.dx = view.width; event.tfinger.dy = view.height;
        event.tfinger.pressure = cancelled ? -1.f : 1.f;
        SDL_PushEvent(&event);
    }

    void pushMouseButton(Uint8 button, bool down)
    {
        int x = 0;
        int y = 0;
        SDL_GetMouseState(&x, &y);
        SDL_Event event{};
        event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        event.button.timestamp = SDL_GetTicks();
        event.button.windowID = currentSDLWindowId();
        event.button.which = 0;
        event.button.button = button;
        event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
        event.button.clicks = down ? 1 : 0;
        event.button.x = x;
        event.button.y = y;
        SDL_PushEvent(&event);
    }


}

@interface OpenMWTouchOverlay : UIView <UIGestureRecognizerDelegate>
- (void)releaseAllInputs;
- (void)closeVirtualController;
- (void)updateInputMode:(CADisplayLink*)link;
- (void)shutdown;
@end

@implementation OpenMWTouchOverlay
{
    OpenMWIOS::Touch::Ownership _ownership;
    Layout _layout;
    SDL_GameController* _virtualController;
    SDL_Joystick* _virtualJoystick;
    int _virtualDeviceIndex;
    std::array<bool, OpenMWIOS::Touch::ActionCount> _pressedActions;
    std::array<bool, 4> _fallbackDirections;
    CADisplayLink* _displayLink;
    UIButton* _warpButton;
    CFTimeInterval _nextWarpLabel;
    BOOL _gameplayMode;
    BOOL _inputReady;
    int _diagnosticBudget;
    ControlProfile _profile;
    OpenMWIOS::Touch::ProfileEditor _editorSession;
    OpenMWIOS::Touch::EditorPinch _editorPinch;
    UIPinchGestureRecognizer* _pinchRecognizer;
    BOOL _editing;
    NSInteger _selectedControl;
    std::uintptr_t _editorTouchId;
    BOOL _editorResizing;
    OpenMWIOS::Touch::Point _editorLastPoint;
    OpenMWIOS::Touch::MenuGesture _menu;
    std::uintptr_t _guiTouchId;
    std::uint64_t _guiTouchToken;
    std::uint32_t _fingerSequence;
    CGPoint _guiLastPoint;
    OpenMWIOS::Touch::TapHold _hudTouch, _weaponTouch, _inventoryTouch;
    OpenMWIOS::Touch::TargetRect _hudRect;
    Action _hudTap, _hudHold;
    std::uint32_t _hudGeneration;
    std::uint32_t _hiddenActions;
    OpenMWIOS::Touch::UseGesture _useGesture;
    OpenMWIOS::Touch::ParryGesture _parryGesture;
    std::uintptr_t _consumedMenuLongPressId;
}

- (instancetype)initWithFrame:(CGRect)frame
{
    self = [super initWithFrame:frame];
    if (self)
    {
        self.backgroundColor = UIColor.clearColor;
        self.opaque = NO;
        self.multipleTouchEnabled = YES;
        self.userInteractionEnabled = YES;
        self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        _virtualController = nullptr;
        _virtualJoystick = nullptr;
        _virtualDeviceIndex = -1;
        _pressedActions.fill(false);
        _fallbackDirections.fill(false);
        _gameplayMode = NO;
        _inputReady = NO;
        _diagnosticBudget = DiagnosticBudget;
        _editing = NO;
        _selectedControl = -1;
        _editorTouchId = 0;
        _editorResizing = NO;
        _menu.cancel();
        _consumedMenuLongPressId = 0;
        _editorSession.changed();
        [self rebuildLayout];
        [self loadProfile];
        _pinchRecognizer = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(editorPinched:)];
        _pinchRecognizer.delegate = self;
        _pinchRecognizer.enabled = NO;
        _pinchRecognizer.cancelsTouchesInView = YES;
        [self addGestureRecognizer:_pinchRecognizer];
        [_pinchRecognizer release]; // UIView owns the recognizer


        _warpButton = [UIButton buttonWithType:UIButtonTypeCustom];
        _warpButton.titleLabel.font = [UIFont monospacedDigitSystemFontOfSize:11 weight:UIFontWeightSemibold];
        _warpButton.backgroundColor = [UIColor colorWithWhite:0 alpha:0.6];
        _warpButton.layer.cornerRadius = 8;
        _warpButton.hidden = YES;
        _warpButton.accessibilityHint = @"Cycle stock, held world and late look";
        [_warpButton addTarget:self action:@selector(cycleFrameWarp:) forControlEvents:UIControlEventTouchUpInside];
        [self addSubview:_warpButton];

        _displayLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(updateInputMode:)];
        [_displayLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(suspendInput:)
            name:UIApplicationWillResignActiveNotification object:nil];
        self.hidden = YES;
    }
    return self;
}

- (void)closeVirtualController
{
    if (!_virtualController)
        return;
    // Device indices shift when physical devices connect; detach by live instance.
    const SDL_JoystickID instance = SDL_JoystickInstanceID(_virtualJoystick);
    int index = -1;
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_JoystickGetDeviceInstanceID(i) == instance)
            index = i;
    SDL_GameControllerClose(_virtualController);
    _virtualController = nullptr;
    _virtualJoystick = nullptr;
    if (index >= 0)
        SDL_JoystickDetachVirtual(index);
    _virtualDeviceIndex = -1;
}

- (void)cycleFrameWarp:(UIButton*)sender
{
    (void)sender;
    if (!_inputReady || !_gameplayMode || _editing) return;
    FW::requested.store(static_cast<FW::Mode>((static_cast<unsigned>(FW::requested.load()) + 1) % 3));
    ++FW::epoch;
    _nextWarpLabel = 0;
}

- (void)suspendInput:(NSNotification*)notification
{
    (void)notification;
    FW::touchActive.store(false);
    ++FW::epoch;
    [self releaseAllInputs];
    if (_editing)
        [self leaveEditorSaving:NO];
    _consumedMenuLongPressId = 0;
    _inputReady = NO;
    self.hidden = YES;
}

- (void)shutdown
{
    [_displayLink invalidate]; // breaks the display-link -> view retain cycle
    _displayLink = nil;
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [self suspendInput:nil];
    [self closeVirtualController];
}

- (void)dealloc
{
    [self shutdown];
    [super dealloc];
}

- (void)layoutSubviews
{
    [super layoutSubviews];
    const CGRect buttonRect = CGRectMake(CGRectGetMidX(self.bounds) - 82, self.safeAreaInsets.top + 2, 164, 32);
    if (!CGRectEqualToRect(_warpButton.frame, buttonRect))
        _warpButton.frame = buttonRect;
    ++FW::epoch;
    _editorPinch.finish(_layout, true);
    [self releaseAllInputs];
    if (_editing)
        [self captureLayoutIntoProfile];
    [self rebuildLayout];
}

- (void)safeAreaInsetsDidChange
{
    [super safeAreaInsetsDidChange];
    [self setNeedsLayout];
}

- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent*)event
{
    (void)event;
    if (!_inputReady)
        return NO;
    if (_editing)
        return YES;
    if (_gameplayMode && !_editing)
        return YES;

    // Own menu touches: swipe scrolls, tap selects, hold-then-drag preserves desktop dragging.
    // Overlay controls are still resolved first in touchesBegan.
    return YES;
}

- (void)rebuildLayout
{
    const UIEdgeInsets insets = self.safeAreaInsets;
    _layout = OpenMWIOS::Touch::makeLayout(CGRectGetWidth(self.bounds), CGRectGetHeight(self.bounds),
        { static_cast<float>(insets.top), static_cast<float>(insets.left), static_cast<float>(insets.bottom),
            static_cast<float>(insets.right) });
    {
        const float width = std::max(static_cast<float>(CGRectGetWidth(self.bounds)), 1.f);
        const float height = std::max(static_cast<float>(CGRectGetHeight(self.bounds)), 1.f);
        std::lock_guard<std::mutex> lock(OpenMWIOS::Touch::sHudMutex);
        OpenMWIOS::Touch::sMenuSafeArea = { static_cast<float>(insets.left) / width,
            static_cast<float>(insets.top) / height, 1.f - static_cast<float>(insets.right) / width,
            1.f - static_cast<float>(insets.bottom) / height };
    }
    OpenMWIOS::Touch::applyProfile(_layout, _profile);
    [self diagnose:"touch_layout_geometry"
             detail:[NSString stringWithFormat:@"bounds=%.1fx%.1f;safe=%.1f,%.1f,%.1f,%.1f;custom=%d",
                 self.bounds.size.width, self.bounds.size.height, insets.top, insets.left, insets.bottom,
                 insets.right, _profile.customized ? 1 : 0]];
    [self setNeedsDisplay];
}

- (void)loadProfile
{
    _profile = OpenMWIOS::Touch::profileFromLayout(_layout);
    id stored = [NSUserDefaults.standardUserDefaults objectForKey:TouchProfileDefaultsKey];
    if (![stored isKindOfClass:NSDictionary.class])
        return;
    for (NSString* key in @[@"version", @"opacity", @"movementRadius"])
        if (![stored[key] isKindOfClass:NSNumber.class])
            return;
    if ([stored[@"version"] unsignedIntValue] != OpenMWIOS::Touch::ProfileVersion)
        return;
    NSArray* controls = stored[@"controls"];
    if (![controls isKindOfClass:NSArray.class] || !OpenMWIOS::Touch::supportedProfileControlCount(controls.count))
        return;
    ControlProfile candidate = _profile;
    candidate.customized = true;
    candidate.idleOpacity = [stored[@"opacity"] floatValue];
    candidate.movementRadius = [stored[@"movementRadius"] floatValue];
    // Migrate the twelve-button profile without moving any existing button.
    for (std::size_t index = 0; index < controls.count; ++index)
    {
        id item = controls[index];
        if (![item isKindOfClass:NSDictionary.class])
            return;
        for (NSString* key in @[@"x", @"y", @"radius"])
            if (![item[key] isKindOfClass:NSNumber.class])
                return;
        candidate.buttons[index].center = { [item[@"x"] floatValue], [item[@"y"] floatValue] };
        candidate.buttons[index].radius = [item[@"radius"] floatValue];
    }
    if (!OpenMWIOS::Touch::validProfile(candidate))
        return;
    _profile = candidate;
    [self rebuildLayout];
}

- (void)captureLayoutIntoProfile
{
    _profile.version = OpenMWIOS::Touch::ProfileVersion;
    _profile.customized = true;
    _profile.movementRadius = _layout.movementRadius / OpenMWIOS::Touch::safeShortSide(_layout);
    for (std::size_t index = 0; index < OpenMWIOS::Touch::ActionCount; ++index)
        OpenMWIOS::Touch::updateProfileButton(_profile, _layout, index);
}

- (void)saveProfile
{
    [self captureLayoutIntoProfile];
    NSMutableArray* controls = [NSMutableArray arrayWithCapacity:OpenMWIOS::Touch::ActionCount];
    for (const auto& control : _profile.buttons)
    {
        [controls addObject:@{
            @"x" : @(control.center.x),
            @"y" : @(control.center.y),
            @"radius" : @(control.radius),
        }];
    }
    NSDictionary* stored = @{
        @"version" : @(OpenMWIOS::Touch::ProfileVersion),
        @"opacity" : @(_profile.idleOpacity),
        @"movementRadius" : @(_profile.movementRadius),
        @"controls" : controls,
    };
    [NSUserDefaults.standardUserDefaults setObject:stored forKey:TouchProfileDefaultsKey];
}

- (CGRect)editorToolbarRect
{
    const CGFloat width = MIN(CGRectGetWidth(self.bounds) - self.safeAreaInsets.left - self.safeAreaInsets.right - 24.f, 460.f);
    return CGRectMake(CGRectGetMidX(self.bounds) - width * 0.5f,
        CGRectGetHeight(self.bounds) - self.safeAreaInsets.bottom - 54.f, width, 42.f);
}

- (OpenMWIOS::Touch::Circle)editorMovementPreview
{
    const float radius = _layout.movementRadius;
    return { { _layout.safeArea.left + radius + 18.f,
                 _layout.height - _layout.safeArea.bottom - radius - 70.f },
        radius };
}

- (NSInteger)editorToolbarItemAtPoint:(CGPoint)point
{
    const CGRect toolbar = [self editorToolbarRect];
    if (!CGRectContainsPoint(toolbar, point))
        return -1;
    const CGFloat itemWidth = CGRectGetWidth(toolbar) / 5.f;
    return MIN(4, MAX(0, static_cast<NSInteger>((point.x - CGRectGetMinX(toolbar)) / itemWidth)));
}

- (BOOL)gestureRecognizerShouldBegin:(UIGestureRecognizer*)recognizer
{
    return recognizer == _pinchRecognizer && _editing && _selectedControl >= 0
        && _selectedControl <= static_cast<NSInteger>(OpenMWIOS::Touch::ActionCount);
}

- (void)editorPinched:(UIPinchGestureRecognizer*)gesture
{
    if (!_editing) return;
    if (gesture.state == UIGestureRecognizerStateBegan)
    {
        _editorTouchId = 0;
        _editorResizing = NO;
        _editorPinch.begin(true, static_cast<int>(_selectedControl), _layout);
    }
    if (gesture.state == UIGestureRecognizerStateChanged || gesture.state == UIGestureRecognizerStateEnded)
    {
        _editorPinch.update(_layout, gesture.scale);
        _editorSession.changed();
    }
    if (gesture.state == UIGestureRecognizerStateEnded)
        _editorPinch.finish(_layout, false);
    if (gesture.state == UIGestureRecognizerStateCancelled || gesture.state == UIGestureRecognizerStateFailed)
        _editorPinch.finish(_layout, true);
    [self setNeedsDisplay];
}

- (void)enterEditor
{
    const std::uintptr_t triggeringTouch = _menu.touch();
    [self releaseAllInputs];
    _consumedMenuLongPressId = triggeringTouch;
    _editorSession.begin(_profile);
    _editing = YES;
    _pinchRecognizer.enabled = YES;
    _selectedControl = static_cast<NSInteger>(Action::Pause);
    _editorSession.changed();
    [self diagnose:"touch_editor" detail:@"state=entered;trigger=menu-long-press;input=suppressed"];
    [self setNeedsDisplay];
}

- (void)leaveEditorSaving:(BOOL)save
{
    _editorPinch.finish(_layout, false);
    _pinchRecognizer.enabled = NO;
    if (save)
        [self saveProfile];
    else
    {
        _editorSession.finish(false, _profile);
        [self rebuildLayout];
    }
    _editorSession.finish(save == YES, _profile);
    _editing = NO;
    _selectedControl = -1;
    _editorTouchId = 0;
    _editorSession.changed();
    [self diagnose:"touch_editor" detail:save ? @"state=done;profile=saved" : @"state=cancelled;profile=restored"];
    [self setNeedsDisplay];
}

- (void)activateEditorToolbarItem:(NSInteger)item
{
    switch (item)
    {
        case 0:
            _profile.idleOpacity = OpenMWIOS::Touch::clamp(_profile.idleOpacity - 0.05f, 0.05f, 0.85f);
            break;
        case 1:
            _profile.idleOpacity = OpenMWIOS::Touch::clamp(_profile.idleOpacity + 0.05f, 0.05f, 0.85f);
            break;
        case 2:
            [self leaveEditorSaving:YES];
            return;
        case 3:
            [self captureLayoutIntoProfile];
            _editorSession.reset(_layout, _profile);
            break;
        case 4:
            [self leaveEditorSaving:NO];
            return;
    }
    [self setNeedsDisplay];
}

- (void)diagnose:(const char*)milestone detail:(NSString*)detail
{
    if (_diagnosticBudget <= 0)
        return;
    --_diagnosticBudget;
    openmw_ios_log(milestone, detail.UTF8String);
}

- (void)updateInputMode:(CADisplayLink*)displayLink
{
    (void)displayLink;
    const BOOL inputReady = sTouchEnabled && currentSDLWindow()
        && SDL_WasInit(SDL_INIT_VIDEO) != 0
        && UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
    const BOOL gameplayMode = inputReady && sGameplayMode;
    if (inputReady != _inputReady || gameplayMode != _gameplayMode)
    {
        [self releaseAllInputs];
        if (!inputReady && _editing)
            [self leaveEditorSaving:NO];
        _inputReady = inputReady;
        _gameplayMode = gameplayMode;
        self.hidden = !_inputReady;
        if (!_inputReady)
            [self closeVirtualController];
        [self setNeedsDisplay];
        [self diagnose:"touch_mode_transition"
            detail:_gameplayMode ? @"mode=gameplay" : @"mode=gui;tap-select-drag-scroll"];
    }
    const bool canCompare = _inputReady && _gameplayMode && !_editing;
    if (FW::touchActive.exchange(canCompare) != canCompare) ++FW::epoch;
    _warpButton.hidden = !canCompare;
    const CFTimeInterval now = CACurrentMediaTime();
    if (canCompare && now >= _nextWarpLabel)
    {
        _nextWarpLabel = now + 0.5;
        const auto mode = FW::requested.load();
        NSString* name = mode == FW::Mode::Stock ? @"Stock" : mode == FW::Mode::Hold ? @"Hold" : @"Look";
        NSString* title = [NSString stringWithFormat:@"FW %@%@  %uW %uT %uC", name,
            FW::bypassHz.load() ? @"*" : @"", FW::worldHz.load(), FW::tickHz.load(), FW::correctedHz.load()];
        [_warpButton setTitle:title forState:UIControlStateNormal];
    }
    [self setAction:Action::Parry pressed:_parryGesture.pressed(CACurrentMediaTime(),
        _inputReady && _gameplayMode && !_editing && sWeaponReady.load())];
    if (_inputReady && _gameplayMode && !_editing && _useGesture.update(CACurrentMediaTime()))
        [self setPhysicsGrab:YES];
    if (_inputReady && _gameplayMode && !_editing)
    {
        const auto targets = OpenMWIOS::Touch::hudTargets();
        const auto target = OpenMWIOS::Touch::hudTarget(targets, _hudTap);
        if (_hudGeneration != OpenMWIOS::Touch::inputGeneration() || !(_hudRect == target)) _hudTouch.cancel();
        if (OpenMWIOS::Touch::hudHasHold(_hudTap) && _hudTouch.update(CACurrentMediaTime()) == OpenMWIOS::Touch::TapHold::Result::Hold)
            [self pulseAction:_hudHold haptic:true];
    }
    const auto hidden = [self hiddenHudActions];
    if (hidden != _hiddenActions) { _hiddenActions = hidden; [self setNeedsDisplay]; }
    if (_inputReady && !_editing && _menu.expired(CACurrentMediaTime()))
        [self enterEditor];
}

- (std::uint32_t)hiddenHudActions
{
    if (!_gameplayMode || _editing) return 0;
    return OpenMWIOS::Touch::hudHiddenActions(OpenMWIOS::Touch::hudTargets());
}

- (void)pulseAction:(Action)action haptic:(bool)haptic
{
    if (haptic)
    {
        UIImpactFeedbackGenerator* feedback = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];
        [feedback impactOccurred];
        [feedback release];
    }
    [self setAction:action pressed:true];
    SDL_JoystickUpdate();
    [self setAction:action pressed:false];
    SDL_JoystickUpdate();
}

- (BOOL)ensureVirtualController
{
    if (_virtualJoystick)
        return YES;
    if ((SDL_WasInit(SDL_INIT_JOYSTICK) & SDL_INIT_JOYSTICK) == 0)
        return NO;

    SDL_VirtualJoystickDesc descriptor{};
    descriptor.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    descriptor.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    descriptor.naxes = SDL_CONTROLLER_AXIS_MAX;
    descriptor.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    descriptor.nhats = 0;
    descriptor.axis_mask = (Uint32{ 1 } << SDL_CONTROLLER_AXIS_MAX) - 1u;
    descriptor.button_mask = (Uint32{ 1 } << SDL_CONTROLLER_BUTTON_MAX) - 1u;
    descriptor.name = "OpenMW iOS Touch Controller";

    _virtualDeviceIndex = SDL_JoystickAttachVirtualEx(&descriptor);
    if (_virtualDeviceIndex < 0)
    {
        [self diagnose:"touch_virtual_controller" detail:[NSString stringWithFormat:@"attach=failed;error=%s", SDL_GetError()]];
        return NO;
    }

    _virtualController = SDL_GameControllerOpen(_virtualDeviceIndex);
    if (!_virtualController)
    {
        [self diagnose:"touch_virtual_controller" detail:[NSString stringWithFormat:@"open=failed;error=%s", SDL_GetError()]];
        SDL_JoystickDetachVirtual(_virtualDeviceIndex);
        _virtualDeviceIndex = -1;
        return NO;
    }
    _virtualJoystick = SDL_GameControllerGetJoystick(_virtualController);
    SDL_JoystickSetVirtualAxis(_virtualJoystick, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_JOYSTICK_AXIS_MIN);
    SDL_JoystickSetVirtualAxis(_virtualJoystick, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, SDL_JOYSTICK_AXIS_MIN);
    SDL_JoystickUpdate();

    [self diagnose:"touch_virtual_controller"
             detail:@"attached=yes;axes=leftx,lefty,triggers;buttons=a,b,x,y,start,leftstick,leftshoulder"];
    return YES;
}

- (void)setFallbackDirection:(std::size_t)index scancode:(SDL_Scancode)scancode pressed:(bool)pressed
{
    if (_fallbackDirections[index] == pressed)
        return;
    _fallbackDirections[index] = pressed;
    pushKey(scancode, pressed);
}

- (void)updateMovementFrom:(OpenMWIOS::Touch::Point)origin to:(OpenMWIOS::Touch::Point)point
{
    const auto vector = OpenMWIOS::Touch::movementVector(origin, _layout.movementRadius, point, MovementDeadZone);
    if ([self ensureVirtualController])
    {
        SDL_JoystickSetVirtualAxis(_virtualJoystick, SDL_CONTROLLER_AXIS_LEFTX,
            static_cast<Sint16>(std::lround(vector.x * static_cast<float>(SDL_JOYSTICK_AXIS_MAX))));
        SDL_JoystickSetVirtualAxis(_virtualJoystick, SDL_CONTROLLER_AXIS_LEFTY,
            static_cast<Sint16>(std::lround(vector.y * static_cast<float>(SDL_JOYSTICK_AXIS_MAX))));
    }
    else
    {
        constexpr float DigitalThreshold = 0.35f;
        [self setFallbackDirection:0 scancode:SDL_SCANCODE_W pressed:vector.y < -DigitalThreshold];
        [self setFallbackDirection:1 scancode:SDL_SCANCODE_S pressed:vector.y > DigitalThreshold];
        [self setFallbackDirection:2 scancode:SDL_SCANCODE_A pressed:vector.x < -DigitalThreshold];
        [self setFallbackDirection:3 scancode:SDL_SCANCODE_D pressed:vector.x > DigitalThreshold];
    }
    [self setNeedsDisplay];
}

- (void)releaseMovement
{
    if (_virtualJoystick)
    {
        SDL_JoystickSetVirtualAxis(_virtualJoystick, SDL_CONTROLLER_AXIS_LEFTX, 0);
        SDL_JoystickSetVirtualAxis(_virtualJoystick, SDL_CONTROLLER_AXIS_LEFTY, 0);
        SDL_JoystickUpdate();
    }
    [self setFallbackDirection:0 scancode:SDL_SCANCODE_W pressed:false];
    [self setFallbackDirection:1 scancode:SDL_SCANCODE_S pressed:false];
    [self setFallbackDirection:2 scancode:SDL_SCANCODE_A pressed:false];
    [self setFallbackDirection:3 scancode:SDL_SCANCODE_D pressed:false];
    [self setNeedsDisplay];
}

- (void)setAction:(Action)action pressed:(bool)pressed
{
    const std::size_t index = static_cast<std::size_t>(action);
    if (_pressedActions[index] == pressed)
        return;
    _pressedActions[index] = pressed;

    BOOL dispatched = NO;
    if ([self ensureVirtualController])
    {
        const int button = controllerButtonForAction(action);
        const int axis = controllerAxisForAction(action);
        if (button >= 0)
        {
            SDL_JoystickSetVirtualButton(_virtualJoystick, button, pressed ? SDL_PRESSED : SDL_RELEASED);
            dispatched = YES;
        }
        else if (axis >= 0)
        {
            SDL_JoystickSetVirtualAxis(_virtualJoystick, axis, pressed ? SDL_JOYSTICK_AXIS_MAX : SDL_JOYSTICK_AXIS_MIN);
            dispatched = YES;
        }
    }
    if (dispatched)
        SDL_JoystickUpdate();
    if (!dispatched)
    {
        if (action == Action::Attack)
            pushMouseButton(SDL_BUTTON_LEFT, pressed);
        else if (action == Action::Inventory)
            pushMouseButton(SDL_BUTTON_RIGHT, pressed);
        else
            pushKey(fallbackScancodeForAction(action), pressed);
    }

    [self diagnose:"touch_action_dispatch"
             detail:[NSString stringWithFormat:@"action=%@;pressed=%@;path=%@", labelForAction(action),
                         pressed ? @"yes" : @"no", _virtualJoystick ? @"virtual-controller" : @"fallback"]];
    [self setNeedsDisplay];
}

- (void)setPhysicsGrab:(BOOL)pressed
{
    // Misc1 has no default gameplay binding. Companion Lua binds it only to
    // GrabPhysicsObject; never use Lua "Use", which means attack/throw.
    if (_virtualJoystick)
    {
        SDL_JoystickSetVirtualButton(_virtualJoystick, SDL_CONTROLLER_BUTTON_MISC1,
            pressed ? SDL_PRESSED : SDL_RELEASED);
        SDL_JoystickUpdate();
    }
}

- (void)releaseAllInputs
{
    [self setPhysicsGrab:NO];
    _useGesture.cancel();
    _parryGesture.cancel();
    _menu.cancel();
    if (_guiTouchId)
        pushMenuFinger(SDL_FINGERUP, _guiTouchToken, _guiLastPoint, self.bounds.size, true);
    _guiTouchId = 0;
    _hudTouch.cancel(); _weaponTouch.cancel(); _inventoryTouch.cancel();
    for (const auto& [identifier, binding] : _ownership.bindings())
    {
        (void)identifier;
        if (binding.role == Role::Button && binding.action)
            [self setAction:*binding.action pressed:false];
    }
    _ownership.clear();
    _editorTouchId = 0;
    _editorResizing = NO;
    [self releaseMovement];
    for (std::size_t index = 0; index < _pressedActions.size(); ++index)
    {
        if (_pressedActions[index])
            [self setAction:static_cast<Action>(index) pressed:false];
    }
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)event;
    for (UITouch* touch in touches)
    {
        if (!_inputReady)
            continue;
        const CGPoint location = [touch locationInView:self];
        const OpenMWIOS::Touch::Point point{ static_cast<float>(location.x), static_cast<float>(location.y) };

        if (_editing)
        {
            if (_editorPinch.active() || event.allTouches.count > 1) continue;
            if (touchId(touch) == _consumedMenuLongPressId)
                continue;
            const NSInteger toolbarItem = [self editorToolbarItemAtPoint:location];
            if (toolbarItem >= 0)
            {
                [self activateEditorToolbarItem:toolbarItem];
                continue;
            }

            const auto movementPreview = [self editorMovementPreview];
            if (movementPreview.contains(point, 1.15f))
            {
                _selectedControl = OpenMWIOS::Touch::ActionCount;
                _editorTouchId = touchId(touch);
                _editorResizing = YES;
                _editorLastPoint = point;
                continue;
            }
            for (std::size_t index = 0; index < OpenMWIOS::Touch::ActionCount; ++index)
            {
                if (_layout.buttons[index].action == Action::Parry) continue;
                const auto& circle = _layout.buttons[index].bounds;
                if (!circle.contains(point, 1.25f))
                    continue;
                _selectedControl = static_cast<NSInteger>(index);
                _editorTouchId = touchId(touch);
                const float distance = std::hypot(point.x - circle.center.x, point.y - circle.center.y);
                _editorResizing = distance >= circle.radius * 0.68f;
                _editorLastPoint = point;
                break;
            }
            [self setNeedsDisplay];
            continue;
        }

        bool menuHit = false;
        for (const auto& button : _layout.buttons)
        {
            if (button.action != Action::Pause || !button.bounds.contains(point, 1.15f))
                continue;
            menuHit = true; // including a second finger: never fall through to ordinary Pause dispatch
            _menu.begin(touchId(touch), point, CACurrentMediaTime());
            break;
        }
        if (menuHit)
            continue;

        const auto targets = OpenMWIOS::Touch::hudTargets();
        const auto hidden = [self hiddenHudActions];
        bool overlayHit = false;
        for (const auto& button : _layout.buttons)
            if (!(hidden & (1u << static_cast<unsigned>(button.action)))
                && OpenMWIOS::Touch::visibleInMode(button.action, _gameplayMode) && button.bounds.contains(point, 1.15f))
                overlayHit = true;
        if (_gameplayMode && !overlayHit && self.bounds.size.width > 0 && self.bounds.size.height > 0)
        {
            const float x = point.x/self.bounds.size.width, y = point.y/self.bounds.size.height;
            const auto action = OpenMWIOS::Touch::hudActionAt(targets, x, y);
            if (action)
            {
                if (_hudTouch.begin(touchId(touch), point.x, point.y, CACurrentMediaTime()))
                {
                    _hudRect = OpenMWIOS::Touch::hudTarget(targets, *action);
                    _hudTap = *action; _hudHold = Action::Wait; _hudGeneration = targets.generation;
                }
                continue; // a second finger in a HUD target never falls through to camera input
            }
        }
        const auto binding = _ownership.begin(touchId(touch), point, _layout, _gameplayMode, hidden);
        if (!binding)
        {
            if (!_gameplayMode && !_guiTouchId)
            {
                _guiTouchId = touchId(touch); _guiLastPoint = location;
                _guiTouchToken = (std::uint64_t(OpenMWIOS::Touch::inputGeneration()) << 32) | ++_fingerSequence;
                pushMenuFinger(SDL_FINGERDOWN, _guiTouchToken, location, self.bounds.size);
            }
            continue;
        }

        if (binding->role == Role::Movement)
        {
            [self updateMovementFrom:binding->startPoint to:point];
            const auto vector = OpenMWIOS::Touch::movementVector(
                binding->startPoint, _layout.movementRadius, point, MovementDeadZone);
            [self diagnose:"touch_movement_acquired"
                     detail:[NSString stringWithFormat:@"id=%llu;vector=%.3f,%.3f;magnitude=%.3f",
                                 static_cast<unsigned long long>(touchId(touch)), vector.x, vector.y, vector.magnitude]];
        }
        else if (binding->role == Role::Parry)
        {
            if (sWeaponReady.load())
                _parryGesture.begin(touchId(touch), point.x, point.y, CACurrentMediaTime());
            [self setAction:Action::Parry pressed:_parryGesture.pressed(CACurrentMediaTime(), sWeaponReady.load())];
            [self diagnose:"touch_parry_acquired"
                     detail:[NSString stringWithFormat:@"id=%llu", static_cast<unsigned long long>(touchId(touch))]];
        }
        else if (binding->role == Role::Button && binding->action)
        {
            if (*binding->action == Action::Inventory)
                _inventoryTouch.begin(touchId(touch), point.x, point.y, CACurrentMediaTime());
            else if (*binding->action == Action::ReadyWeapon && _gameplayMode)
                _weaponTouch.begin(touchId(touch), point.x, point.y, CACurrentMediaTime());
            else if (*binding->action == Action::Activate && _gameplayMode && [self ensureVirtualController])
                _useGesture.begin(touchId(touch), CACurrentMediaTime());
            else
                [self setAction:*binding->action pressed:true];
            [self diagnose:"touch_action_pressed"
                     detail:[NSString stringWithFormat:@"id=%llu;action=%@",
                                 static_cast<unsigned long long>(touchId(touch)), labelForAction(*binding->action)]];
        }
    }
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)event;
    for (UITouch* touch in touches)
    {
        if (!_inputReady)
            continue;
        const CGPoint location = [touch locationInView:self];
        const OpenMWIOS::Touch::Point point{ static_cast<float>(location.x), static_cast<float>(location.y) };
        if (_editing)
        {
            if (_editorPinch.active()) continue;
            if (touchId(touch) == _consumedMenuLongPressId || touchId(touch) != _editorTouchId)
                continue;
            if (_selectedControl == static_cast<NSInteger>(OpenMWIOS::Touch::ActionCount))
            {
                const auto preview = [self editorMovementPreview];
                _layout.movementRadius = OpenMWIOS::Touch::clamp(
                    std::hypot(point.x - preview.center.x, point.y - preview.center.y), 36.f,
                    OpenMWIOS::Touch::safeShortSide(_layout) * 0.24f);
            }
            else if (_selectedControl >= 0
                && _selectedControl < static_cast<NSInteger>(OpenMWIOS::Touch::ActionCount))
            {
                auto& circle = _layout.buttons[static_cast<std::size_t>(_selectedControl)].bounds;
                if (_editorResizing)
                    circle.radius = std::hypot(point.x - circle.center.x, point.y - circle.center.y);
                else
                {
                    circle.center.x += point.x - _editorLastPoint.x;
                    circle.center.y += point.y - _editorLastPoint.y;
                }
                const float minimum = _layout.buttons[static_cast<std::size_t>(_selectedControl)].action == Action::Pause
                    ? 24.f
                    : 18.f;
                OpenMWIOS::Touch::clampCircleToSafeArea(circle, _layout, minimum);
            }
            _editorLastPoint = point;
            _editorSession.changed();
            [self setNeedsDisplay];
            continue;
        }
        if (touchId(touch) == _menu.touch())
        {
            _menu.move(touchId(touch), point);
            continue;
        }
        if (_hudTouch.owns(touchId(touch)))
        {
            _hudTouch.move(touchId(touch), point.x, point.y,
                _hudRect.contains(point.x/self.bounds.size.width, point.y/self.bounds.size.height));
            continue;
        }
        if (_guiTouchId == touchId(touch))
        {
            _guiLastPoint = location;
            pushMenuFinger(SDL_FINGERMOTION, _guiTouchToken, location, self.bounds.size);
            continue;
        }
        if (_weaponTouch.owns(touchId(touch)))
            _weaponTouch.move(touchId(touch), point.x, point.y, true);
        if (_inventoryTouch.owns(touchId(touch)))
            _inventoryTouch.move(touchId(touch), point.x, point.y, true);
        const auto previous = _ownership.move(touchId(touch), point);
        if (!previous)
            continue;
        if (previous->role == Role::Movement)
            [self updateMovementFrom:previous->startPoint to:point];
        else if (OpenMWIOS::Touch::drivesLook(*previous))
        {
            float dx = point.x - previous->lastPoint.x;
            float dy = point.y - previous->lastPoint.y;
            pushRelativeMouse(dx, dy);
            [self diagnose:"touch_look_delta"
                     detail:[NSString stringWithFormat:@"id=%llu;delta=%.2f,%.2f",
                                 static_cast<unsigned long long>(touchId(touch)), dx, dy]];
        }
    }
}

- (void)finishTouches:(NSSet<UITouch*>*)touches cancelled:(BOOL)cancelled
{
    for (UITouch* touch in touches)
    {
        const std::uintptr_t identifier = touchId(touch);
        if (identifier == _consumedMenuLongPressId)
        {
            _consumedMenuLongPressId = 0;
            continue;
        }
        if (_editing && identifier == _editorTouchId)
        {
            _editorTouchId = 0;
            _editorResizing = NO;
            continue;
        }
        if (identifier == _menu.touch())
        {
            // Handle the threshold even if a slow frame delayed the display link.
            if (!cancelled && _menu.expired(CACurrentMediaTime()))
            {
                [self enterEditor];
                _consumedMenuLongPressId = 0; // this is already the ending touch
            }
            else
            {
                const bool shortTap = _menu.finish(identifier, cancelled == YES);
                OpenMWIOS::Touch::dispatchPauseShortTap(!shortTap, false,
                    [&](bool pressed) { [self setAction:Action::Pause pressed:pressed]; },
                    [] { SDL_JoystickUpdate(); });
            }
            continue;
        }
        if (_hudTouch.owns(identifier))
        {
            const CGPoint end = [touch locationInView:self];
            _hudTouch.move(identifier, end.x, end.y,
                _hudRect.contains(end.x/self.bounds.size.width, end.y/self.bounds.size.height));
            const auto result = _hudTouch.finish(identifier, CACurrentMediaTime(),
                cancelled || _hudGeneration != OpenMWIOS::Touch::inputGeneration()
                    || !(_hudRect == OpenMWIOS::Touch::hudTarget(OpenMWIOS::Touch::hudTargets(), _hudTap)),
                OpenMWIOS::Touch::hudHasHold(_hudTap));
            if (result == OpenMWIOS::Touch::TapHold::Result::Tap) [self pulseAction:_hudTap haptic:false];
            else if (result == OpenMWIOS::Touch::TapHold::Result::Hold) [self pulseAction:_hudHold haptic:true];
            continue;
        }
        if (_guiTouchId == identifier)
        {
            pushMenuFinger(SDL_FINGERUP, _guiTouchToken, [touch locationInView:self], self.bounds.size, cancelled == YES);
            _guiTouchId = 0;
            continue;
        }
        const auto binding = _ownership.end(touchId(touch));
        if (!binding)
            continue;
        if (binding->role == Role::Movement)
        {
            [self releaseMovement];
            [self diagnose:"touch_movement_released" detail:cancelled ? @"cancelled=yes" : @"cancelled=no"];
        }
        else if (binding->role == Role::Parry)
        {
            _parryGesture.finish(touchId(touch), CACurrentMediaTime(), cancelled == YES);
            [self setAction:Action::Parry pressed:_parryGesture.pressed(CACurrentMediaTime(), sWeaponReady.load())];
            [self diagnose:"touch_parry_released" detail:cancelled ? @"cancelled=yes" : @"cancelled=no"];
        }
        else if (binding->role == Role::Button && binding->action)
        {
            if (_inventoryTouch.owns(identifier))
            {
                const CGPoint end = [touch locationInView:self];
                _inventoryTouch.move(identifier, end.x, end.y, true);
                if (_inventoryTouch.finish(identifier, CACurrentMediaTime(), cancelled == YES, false)
                    == OpenMWIOS::Touch::TapHold::Result::Tap)
                    [self pulseAction:Action::Inventory haptic:false];
            }
            else if (_weaponTouch.owns(identifier))
            {
                const CGPoint end = [touch locationInView:self];
                _weaponTouch.move(identifier, end.x, end.y, true);
                const auto result = _weaponTouch.finish(identifier, CACurrentMediaTime(), cancelled == YES, false);
                if (result == OpenMWIOS::Touch::TapHold::Result::Tap) [self pulseAction:Action::ReadyWeapon haptic:false];
            }
            else if (touchId(touch) == _useGesture.touch())
            {
                const auto result = _useGesture.finish(touchId(touch), CACurrentMediaTime(), cancelled == YES);
                [self setPhysicsGrab:NO];
                if (result == OpenMWIOS::Touch::UseGesture::End::Tap)
                {
                    [self setAction:Action::Activate pressed:true];
                    [self setAction:Action::Activate pressed:false];
                }
            }
            else
                [self setAction:*binding->action pressed:false];
            [self diagnose:"touch_action_released"
                     detail:[NSString stringWithFormat:@"action=%@;cancelled=%@", labelForAction(*binding->action),
                                 cancelled ? @"yes" : @"no"]];
        }
    }
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)event;
    [self finishTouches:touches cancelled:NO];
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)event;
    [self finishTouches:touches cancelled:YES];
}

- (void)drawRect:(CGRect)rect
{
    (void)rect;
    CGContextRef context = UIGraphicsGetCurrentContext();
    if (!context)
        return;

    CGContextSaveGState(context);
    CGContextSetLineWidth(context, 2.f);
    CGContextSetStrokeColorWithColor(context, [UIColor colorWithWhite:1.f alpha:0.6f].CGColor);
    CGContextSetFillColorWithColor(context, [UIColor colorWithWhite:0.f alpha:0.24f].CGColor);

    const auto drawCircle = [&](const OpenMWIOS::Touch::Circle& circle, bool filled) {
        const CGRect circleRect = CGRectMake(circle.center.x - circle.radius, circle.center.y - circle.radius,
            circle.radius * 2.f, circle.radius * 2.f);
        if (filled)
            CGContextFillEllipseInRect(context, circleRect);
        CGContextStrokeEllipseInRect(context, circleRect);
    };

    if (_gameplayMode)
    {
        for (const auto& [identifier, binding] : _ownership.bindings())
        {
            (void)identifier;
            if (binding.role == Role::Movement)
            {
                const OpenMWIOS::Touch::Circle dynamicBase{ binding.startPoint, _layout.movementRadius };
                drawCircle(dynamicBase, false);
                const auto vector = OpenMWIOS::Touch::movementVector(
                    binding.startPoint, _layout.movementRadius, binding.lastPoint, 0.f);
                OpenMWIOS::Touch::Point knob = binding.startPoint;
                knob.x += vector.x * _layout.movementRadius * 0.58f;
                knob.y += vector.y * _layout.movementRadius * 0.58f;
                drawCircle({ knob, _layout.movementRadius * 0.28f }, true);
                break;
            }
        }
    }

    NSDictionary<NSAttributedStringKey, id>* attributes = @{
        NSFontAttributeName : [UIFont boldSystemFontOfSize:12.f],
        NSForegroundColorAttributeName : UIColor.whiteColor,
    };
    for (const auto& button : _layout.buttons)
    {
        if (button.action == Action::Parry) continue; // legacy profile slot, no standalone button
        if (!_editing && ((!OpenMWIOS::Touch::visibleInMode(button.action, _gameplayMode))
            || ([self hiddenHudActions] & (1u << static_cast<unsigned>(button.action)))))
            continue;
        const bool pressed = _pressedActions[static_cast<std::size_t>(button.action)];
        UIImage* icon = imageForAction(button.action);
        const CGRect iconRect = CGRectMake(button.bounds.center.x - button.bounds.radius,
            button.bounds.center.y - button.bounds.radius, button.bounds.radius * 2.f, button.bounds.radius * 2.f);
        if (icon)
        {
            CGContextSaveGState(context);
            const CGFloat alpha
                = pressed ? MIN(0.92f, _profile.idleOpacity + 0.42f) : _profile.idleOpacity;
            UIImage* tinted = [icon imageWithTintColor:UIColor.whiteColor renderingMode:UIImageRenderingModeAlwaysOriginal];
            [tinted drawInRect:iconRect blendMode:kCGBlendModeNormal alpha:alpha];
            CGContextRestoreGState(context);
        }
        else
        {
            NSString* label = labelForAction(button.action);
            const CGSize size = [label sizeWithAttributes:attributes];
            const CGPoint origin = CGPointMake(button.bounds.center.x - size.width * 0.5f,
                button.bounds.center.y - size.height * 0.5f);
            [label drawAtPoint:origin withAttributes:attributes];
        }
    }

    if (_editing)
    {
        CGContextSetStrokeColorWithColor(context, [UIColor colorWithRed:0.25f green:0.85f blue:1.f alpha:0.95f].CGColor);
        CGContextSetLineWidth(context, 3.f);
        const auto movement = [self editorMovementPreview];
        drawCircle(movement, false);

        if (_selectedControl >= 0)
        {
            OpenMWIOS::Touch::Circle selected = movement;
            NSString* selectedName = @"MOVE RADIUS";
            if (_selectedControl < static_cast<NSInteger>(OpenMWIOS::Touch::ActionCount))
            {
                const auto& button = _layout.buttons[static_cast<std::size_t>(_selectedControl)];
                selected = button.bounds;
                selectedName = labelForAction(button.action);
            }
            drawCircle({ selected.center, selected.radius + 7.f }, false);
            CGContextSetFillColorWithColor(context, [UIColor colorWithRed:0.25f green:0.85f blue:1.f alpha:0.95f].CGColor);
            CGContextFillEllipseInRect(context, CGRectMake(selected.center.x + selected.radius - 7.f,
                                                       selected.center.y - 7.f, 14.f, 14.f));
            NSDictionary* selectedAttributes = @{
                NSFontAttributeName : [UIFont boldSystemFontOfSize:13.f],
                NSForegroundColorAttributeName : UIColor.whiteColor,
            };
            [selectedName drawAtPoint:CGPointMake(selected.center.x - selected.radius,
                                          selected.center.y - selected.radius - 25.f)
                         withAttributes:selectedAttributes];
        }

        const CGRect toolbar = [self editorToolbarRect];
        UIBezierPath* toolbarPath = [UIBezierPath bezierPathWithRoundedRect:toolbar cornerRadius:10.f];
        [[UIColor colorWithWhite:0.05f alpha:0.88f] setFill];
        [toolbarPath fill];
        NSArray<NSString*>* titles = @[
            @"OPACITY -",
            @"OPACITY +",
            @"DONE",
            _editorSession.resetApplied ? @"UNDO" : (_editorSession.resetArmed ? @"RESET?" : @"RESET"),
            @"CANCEL",
        ];
        const CGFloat itemWidth = CGRectGetWidth(toolbar) / titles.count;
        NSDictionary* toolbarAttributes = @{
            NSFontAttributeName : [UIFont boldSystemFontOfSize:11.f],
            NSForegroundColorAttributeName : UIColor.whiteColor,
        };
        for (NSUInteger index = 0; index < titles.count; ++index)
        {
            NSString* title = titles[index];
            const CGSize size = [title sizeWithAttributes:toolbarAttributes];
            [title drawAtPoint:CGPointMake(CGRectGetMinX(toolbar) + itemWidth * index + (itemWidth - size.width) * 0.5f,
                                   CGRectGetMidY(toolbar) - size.height * 0.5f)
                    withAttributes:toolbarAttributes];
        }
        NSString* help = @"Drag a control to move. Drag its edge dot to resize. Long-press MENU to edit.";
        NSDictionary* helpAttributes = @{
            NSFontAttributeName : [UIFont systemFontOfSize:12.f],
            NSForegroundColorAttributeName : [UIColor colorWithWhite:1.f alpha:0.9f],
        };
        const CGSize helpSize = [help sizeWithAttributes:helpAttributes];
        [help drawAtPoint:CGPointMake(CGRectGetMidX(self.bounds) - helpSize.width * 0.5f,
                              CGRectGetMinY(toolbar) - helpSize.height - 8.f)
              withAttributes:helpAttributes];
    }
    CGContextRestoreGState(context);
}

@end

namespace
{
    // Process-owned view; shutdown is called before InputManager/SDL teardown.
    OpenMWTouchOverlay* sTouchOverlay = nil;

    void onMain(void (^operation)(void))
    {
        if (NSThread.isMainThread)
            operation();
        else
            dispatch_async(dispatch_get_main_queue(), operation);
    }
}

extern "C" void openmw_ios_install_touch_controls(SDL_Window* window)
{
    const Uint32 id = window ? SDL_GetWindowID(window) : 0;
    onMain(^{
        SDL_Window* live = SDL_GetWindowFromID(id);
        SDL_SysWMinfo info{};
        SDL_VERSION(&info.version);
        if (!live || !SDL_GetWindowWMInfo(live, &info) || info.subsystem != SDL_SYSWM_UIKIT)
            return;
        UIView* host = info.info.uikit.window.rootViewController.view;
        if (!host)
            return;
        sWindowId = id;
        if (!sTouchOverlay)
            sTouchOverlay = [[OpenMWTouchOverlay alloc] initWithFrame:host.bounds];
        if (sTouchOverlay.superview != host)
        {
            [sTouchOverlay removeFromSuperview];
            sTouchOverlay.frame = host.bounds;
            [host addSubview:sTouchOverlay];
        }
        [host bringSubviewToFront:sTouchOverlay];
        [sTouchOverlay updateInputMode:nil];
        openmw_ios_log("installed", "host=exact-sdl-uikit-window;profile=V1");
    });
}

extern "C" void openmw_ios_set_touch_enabled(bool enabled)
{
    onMain(^{
        sTouchEnabled = enabled;
        [sTouchOverlay updateInputMode:nil];
    });
}

extern "C" void openmw_ios_set_gameplay_mode(bool gameplay)
{
    onMain(^{
        sGameplayMode = gameplay;
        [sTouchOverlay updateInputMode:nil];
    });
}

extern "C" void openmw_ios_shutdown_touch_controls(void)
{
    onMain(^{
        [sTouchOverlay shutdown];
        [sTouchOverlay removeFromSuperview];
        [sTouchOverlay release];
        sTouchOverlay = nil;
        sWindowId = 0;
        sGameplayMode = false;
    });
}

extern "C" void openmw_ios_set_weapon_ready(bool ready)
{
    sWeaponReady.store(ready);
}

