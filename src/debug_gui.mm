// Native window for the caustic lens scene. Uses AppKit, not SFML.
#include "camera/camera.hpp"
#include "shape/plane.hpp"
#include "shape/model.hpp"
#include "shape/scene.hpp"
#include "material/diffuse_material.hpp"
#include "material/dielectric_material.hpp"
#include "renderer/path_tracing_renderer.hpp"
#include "renderer/normal_renderer.hpp"
#include "thread/thread_pool.hpp"
#include "util/frame.hpp"
#include "util/rng.hpp"

#import <Cocoa/Cocoa.h>
#import "../../cpp/resource_hud.h"
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cctype>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>

#include "debug_gui_core.hpp"

namespace {
NSImage *imageFromRGBA(const std::vector<uint8_t> &rgba, int w, int h) {
    if (w <= 0 || h <= 0 || rgba.size() < static_cast<size_t>(w) * h * 4) return nil;
    // First scanline is the top row, matching the film and the PPM writer.
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL
        pixelsWide:w
        pixelsHigh:h
        bitsPerSample:8
        samplesPerPixel:4
        hasAlpha:YES
        isPlanar:NO
        colorSpaceName:NSCalibratedRGBColorSpace
        bitmapFormat:0
        bytesPerRow:w * 4
        bitsPerPixel:32];
    if (!rep) return nil;
    memcpy(rep.bitmapData, rgba.data(), static_cast<size_t>(w) * h * 4);
    NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(w, h)];
    [image addRepresentation:rep];
    return image;
}

} // namespace

@interface DebugView : NSView <NSWindowDelegate>
- (instancetype)initWithState:(std::shared_ptr<AppState>)state;
@end

@implementation DebugView {
    std::shared_ptr<AppState> state;
    NSImageView *imageView;
    NSTextField *caption;
    NSTextField *status;
    NSSwitch *claySwitch;
    NSPopUpButton *modelPopup;
    BOOL scheduled;
    BOOL gizmoMiss;
}

- (instancetype)initWithState:(std::shared_ptr<AppState>)appState {
    self = [super initWithFrame:NSMakeRect(0, 0, 640, 560)];
    if (!self) return nil;
    state = std::move(appState);

    caption = [self makeCaption:@"渲染态"];
    imageView = [self makeImageView];
    NSStackView *column = [self column:caption image:imageView];

    NSTextField *modelLabel = [self makeCaption:@"模型"];
    modelLabel.font = [NSFont systemFontOfSize:13];
    modelPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    for (const auto &name : state->modelNames) {
        [modelPopup addItemWithTitle:[NSString stringWithUTF8String:name.c_str()]];
    }
    if (state->modelNames.empty()) {
        [modelPopup addItemWithTitle:[NSString stringWithUTF8String:state->currentModel.c_str()]];
    }
    [modelPopup selectItemWithTitle:[NSString stringWithUTF8String:state->currentModel.c_str()]];
    modelPopup.target = self;
    modelPopup.action = @selector(modelChanged:);
    [modelPopup setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView *modelRow = [[NSStackView alloc] init];
    modelRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    modelRow.spacing = 8;
    modelRow.alignment = NSLayoutAttributeCenterY;
    [modelRow addArrangedSubview:modelLabel];
    [modelRow addArrangedSubview:modelPopup];

    NSTextField *renderLabel = [self makeCaption:@"渲染态"];
    renderLabel.font = [NSFont systemFontOfSize:13];
    NSTextField *editLabel = [self makeCaption:@"编辑态"];
    editLabel.font = [NSFont systemFontOfSize:13];
    claySwitch = [[NSSwitch alloc] init];
    claySwitch.target = self;
    claySwitch.action = @selector(claySwitchChanged:);
    claySwitch.state = NSControlStateValueOff;
    NSStackView *clayRow = [[NSStackView alloc] init];
    clayRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    clayRow.spacing = 8;
    clayRow.alignment = NSLayoutAttributeCenterY;
    [clayRow addArrangedSubview:renderLabel];
    [clayRow addArrangedSubview:claySwitch];
    [clayRow addArrangedSubview:editLabel];

    status = [[NSTextField alloc] init];
    status.editable = NO;
    status.bezeled = NO;
    status.drawsBackground = NO;
    status.textColor = [NSColor secondaryLabelColor];
    status.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    status.maximumNumberOfLines = 2;
    status.stringValue = @"正在渲染第一帧…";

    NSStackView *root = [[NSStackView alloc] init];
    root.orientation = NSUserInterfaceLayoutOrientationVertical;
    root.spacing = 8;
    root.edgeInsets = NSEdgeInsetsMake(12, 12, 12, 12);
    root.translatesAutoresizingMaskIntoConstraints = NO;
    [root addArrangedSubview:modelRow];
    [root addArrangedSubview:clayRow];
    [root addArrangedSubview:column];
    [root addArrangedSubview:status];
    [self addSubview:root];
    [ResourceHud attachToView:self];

    [NSLayoutConstraint activateConstraints:@[
        [root.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
        [root.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
        [root.topAnchor constraintEqualToAnchor:self.topAnchor],
        [root.bottomAnchor constraintEqualToAnchor:self.bottomAnchor],
        [imageView.heightAnchor constraintEqualToAnchor:imageView.widthAnchor multiplier:0.75],
        [imageView.widthAnchor constraintGreaterThanOrEqualToConstant:480],
    ]];
    return self;
}

- (NSTextField *)makeCaption:(NSString *)text {
    NSTextField *label = [[NSTextField alloc] init];
    label.editable = NO;
    label.bezeled = NO;
    label.drawsBackground = NO;
    label.stringValue = text;
    label.font = [NSFont boldSystemFontOfSize:13];
    return label;
}

- (NSImageView *)makeImageView {
    NSImageView *view = [[NSImageView alloc] init];
    view.imageScaling = NSImageScaleProportionallyUpOrDown;
    view.imageAlignment = NSImageAlignCenter;
    view.wantsLayer = YES;
    view.layer.backgroundColor = NSColor.blackColor.CGColor;
    [view setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationVertical];
    return view;
}

- (NSStackView *)column:(NSTextField *)title image:(NSImageView *)image {
    NSStackView *col = [[NSStackView alloc] init];
    col.orientation = NSUserInterfaceLayoutOrientationVertical;
    col.spacing = 4;
    col.alignment = NSLayoutAttributeLeading;
    [col addArrangedSubview:title];
    [col addArrangedSubview:image];
    [image setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    return col;
}

- (BOOL)acceptsFirstResponder { return YES; }

- (NSView *)hitTest:(NSPoint)point {
    NSView *hit = [super hitTest:point];
    for (NSView *walk = hit; walk && walk != self; walk = walk.superview) {
        if (walk == claySwitch || walk == modelPopup) return hit;
    }
    return NSPointInRect(point, self.bounds) ? self : nil;
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (self.window) {
        [self.window makeFirstResponder:self];
        [self scheduleBatch];
    }
}

- (void)scheduleBatch {
    if (scheduled || !state || !state->running.load()) return;
    scheduled = YES;
    std::shared_ptr<AppState> kept = state;
    __weak DebugView *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (!kept->running.load()) return;
        kept->renderBatch();
        dispatch_async(dispatch_get_main_queue(), ^{
            DebugView *view = weakSelf;
            if (!view) return;
            view->scheduled = NO;
            if (!kept->running.load()) return;
            [view refresh];
            if (kept->awake.load() && kept->running.load()) [view scheduleBatch];
        });
    });
}

- (void)refresh {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0, spp = 0, batch = 1;
    ViewMode mode = ViewMode::Render;
    bool clay = false;
    std::string note;
    GizmoFrame gizmo;
    int activeAxis = -1;
    {
        std::lock_guard<std::mutex> lock(state->imageMutex);
        pixels = state->rgba;
        w = state->shownW;
        h = state->shownH;
        spp = state->shownSpp;
        batch = state->shownBatch;
        mode = state->shownView;
        clay = state->shownClay;
        note = state->shownNote;
        gizmo = state->gizmoFrame;
    }
    if (state->gizmoDragging) activeAxis = state->gizmoAxis;
    if (clay) drawGizmo(pixels, w, h, gizmo, activeAxis);
    imageView.image = imageFromRGBA(pixels, w, h);
    caption.stringValue = clay ? @"编辑态" : (mode == ViewMode::Normal ? @"法线" : @"渲染态");

    NSString *extra = note.empty() ? @"" : [NSString stringWithFormat:@"    %@", [NSString stringWithUTF8String:note.c_str()]];
    if (clay) {
        status.stringValue = [NSString stringWithFormat:
            @"编辑态%@\n拖箭头平移，拖圆环旋转，拖端点方块缩放。空白处拖拽转相机   WASD 移动   滚轮变焦   松开后写入场景 JSON",
            extra];
    } else {
        status.stringValue = [NSString stringWithFormat:
            @"spp %d    每轮 %d    %dx%d    %s%@\n拖拽旋转   WASD 移动   空格/Shift 升降   滚轮变焦   开关切到编辑态   V 法线   1/2/3 分辨率   -/= 每轮采样   R 重置   P 保存   Esc 退出",
            spp, batch, w, h, viewName(mode, clay), extra];
    }
    self.window.title = clay ? @"焦散透镜  编辑态" : [NSString stringWithFormat:@"焦散透镜  spp %d", spp];
}

- (void)wake {
    state->inputEpoch.fetch_add(1);
    state->awake.store(true);
    [self scheduleBatch];
}

- (void)modelChanged:(NSPopUpButton *)sender {
    NSString *title = sender.titleOfSelectedItem;
    if (!title) return;
    {
        std::lock_guard<std::mutex> lock(state->inputMutex);
        state->pendingModel = title.UTF8String;
        state->note = std::string("正在读取 ") + title.UTF8String;
    }
    state->meshDirty.store(true);
    state->clayEpoch.fetch_add(1);
    [self wake];
}

- (void)claySwitchChanged:(NSSwitch *)sender {
    {
        std::lock_guard<std::mutex> lock(state->inputMutex);
        state->editMode = sender.state == NSControlStateValueOn;
        state->reset = true;
        state->note = state->editMode
            ? formatTrs(state->meshTranslate, state->meshRotate, state->meshScale)
            : state->sceneNote;
    }
    state->clayEpoch.fetch_add(1);
    [self wake];
}
- (void)setHeld:(uint32_t)bit down:(BOOL)down {
    if (down) state->held.fetch_or(bit);
    else state->held.fetch_and(~bit);
    if (down) [self wake];
}

- (void)keyDown:(NSEvent *)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) {
        NSString *ch = event.charactersIgnoringModifiers.lowercaseString;
        if ([ch isEqualToString:@"q"]) {
            state->running.store(false);
            [NSApp terminate:nil];
        }
        return;
    }
    NSString *ch = event.charactersIgnoringModifiers.lowercaseString;
    if ([ch isEqualToString:@"w"]) { [self setHeld:KeyW down:YES]; return; }
    if ([ch isEqualToString:@"a"]) { [self setHeld:KeyA down:YES]; return; }
    if ([ch isEqualToString:@"s"]) { [self setHeld:KeyS down:YES]; return; }
    if ([ch isEqualToString:@"d"]) { [self setHeld:KeyD down:YES]; return; }
    if ([ch isEqualToString:@"p"] && !event.isARepeat) {
        std::lock_guard<std::mutex> lock(state->inputMutex);
        state->save = true;
        [self wake];
        return;
    }
    if ([ch isEqualToString:@"r"] && !event.isARepeat) {
        std::lock_guard<std::mutex> lock(state->inputMutex);
        state->reset = true;
        [self wake];
        return;
    }
    if ([ch isEqualToString:@"v"] && !event.isARepeat) {
        std::lock_guard<std::mutex> lock(state->inputMutex);
        if (state->editMode) return;
        state->view = state->view == ViewMode::Render ? ViewMode::Normal : ViewMode::Render;
        state->reset = true;
        state->note.clear();
        [self wake];
        return;
    }
    if ([ch isEqualToString:@"1"] || [ch isEqualToString:@"2"] || [ch isEqualToString:@"3"]) {
        if (event.isARepeat) return;
        int w = 360, h = 270;
        if ([ch isEqualToString:@"2"]) { w = 480; h = 360; }
        if ([ch isEqualToString:@"3"]) { w = 640; h = 480; }
        std::lock_guard<std::mutex> lock(state->inputMutex);
        state->pendingW = w;
        state->pendingH = h;
        state->note.clear();
        [self wake];
        return;
    }
    if ([ch isEqualToString:@"-"] || [ch isEqualToString:@"="]) {
        if (event.isARepeat) return;
        std::lock_guard<std::mutex> lock(state->inputMutex);
        if ([ch isEqualToString:@"-"]) state->sppBatch = std::max(1, state->sppBatch / 2);
        else state->sppBatch = std::min(8, state->sppBatch * 2);
        [self wake];
        return;
    }
    switch (event.keyCode) {
    case 49: [self setHeld:KeyUp down:YES]; break;          // space
    case 56: case 60: [self setHeld:KeyDown down:YES]; break; // shift
    case 126: [self setHeld:KeyUp down:YES]; break;
    case 125: [self setHeld:KeyDown down:YES]; break;
    case 53:
        state->running.store(false);
        [NSApp terminate:nil];
        break;
    default: break;
    }
}

- (void)keyUp:(NSEvent *)event {
    NSString *ch = event.charactersIgnoringModifiers.lowercaseString;
    if ([ch isEqualToString:@"w"]) [self setHeld:KeyW down:NO];
    else if ([ch isEqualToString:@"a"]) [self setHeld:KeyA down:NO];
    else if ([ch isEqualToString:@"s"]) [self setHeld:KeyS down:NO];
    else if ([ch isEqualToString:@"d"]) [self setHeld:KeyD down:NO];
    else if (event.keyCode == 49 || event.keyCode == 126) [self setHeld:KeyUp down:NO];
    else if (event.keyCode == 56 || event.keyCode == 60 || event.keyCode == 125) [self setHeld:KeyDown down:NO];
}

- (BOOL)filmPixel:(NSEvent *)event pixel:(glm::vec2 &)pixel clamp:(BOOL)clamp {
    NSPoint local = [imageView convertPoint:event.locationInWindow fromView:nil];
    const NSRect bounds = imageView.bounds;
    int width = 0;
    int height = 0;
    {
        std::lock_guard<std::mutex> lock(state->imageMutex);
        width = state->shownW;
        height = state->shownH;
    }
    if (width < 1 || height < 1 || bounds.size.width < 1 || bounds.size.height < 1) return NO;
    if (!clamp && !NSPointInRect(local, bounds)) return NO;
    const float x = glm::clamp(static_cast<float>(local.x / bounds.size.width), 0.f, 1.f);
    const float y = glm::clamp(static_cast<float>(1.f - local.y / bounds.size.height), 0.f, 1.f);
    pixel = { x * width, y * height };
    return YES;
}

- (void)mouseDown:(NSEvent *)event {
    glm::vec2 pixel;
    if ([self filmPixel:event pixel:pixel clamp:NO] && state->beginGizmo(pixel)) return;
    gizmoMiss = YES;
}

- (void)mouseUp:(NSEvent *)event {
    if (state->gizmoDragging) {
        state->endGizmo();
        [self wake];
    }
    gizmoMiss = NO;
}

- (void)mouseDragged:(NSEvent *)event {
    if (state->gizmoDragging) {
        glm::vec2 pixel;
        if ([self filmPixel:event pixel:pixel clamp:YES]) state->dragGizmo(pixel);
        [self wake];
        return;
    }
    if (!gizmoMiss) return;
    std::lock_guard<std::mutex> lock(state->inputMutex);
    state->turnX += event.deltaX;
    state->turnY += event.deltaY;
    [self wake];
}

- (void)scrollWheel:(NSEvent *)event {
    std::lock_guard<std::mutex> lock(state->inputMutex);
    state->zoomDelta += event.scrollingDeltaY * 0.15f;
    [self wake];
}

- (void)windowWillClose:(NSNotification *)notification {
    state->running.store(false);
    [NSApp terminate:nil];
}

@end


int main(int argc, char **argv) {
    @autoreleasepool {
        const bool dump = argc > 1 && std::string(argv[1]) == "--dump";
        std::filesystem::path scenePath;
        if (!dump && argc > 1) scenePath = argv[1];
        if (scenePath.empty()) scenePath = findSceneJson();
        if (scenePath.empty()) {
            std::cerr << "找不到场景 JSON renderer/Scenes/caustics-lens.json\n";
            return 1;
        }
        SceneDesc desc;
        try {
            desc = loadSceneDesc(scenePath);
        } catch (const std::exception &error) {
            std::cerr << error.what() << "\n";
            return 1;
        }
        auto triangles = loadObjTriangles(desc.meshPath, static_cast<size_t>(std::max(0, desc.triMax)));
        if (triangles.empty()) {
            std::cerr << "透镜网格没有三角形：" << desc.meshPath << "\n";
            return 1;
        }
        std::cerr << "场景 " << scenePath << "\n网格 " << desc.meshPath << "  " << triangles.size() << " 面\n";
        auto state = std::make_shared<AppState>(360, 270, desc, std::move(triangles));
        state->catalog = std::move(desc.catalog);
        state->fallback = std::move(desc.fallback);
        state->sceneJson = scenePath;
        state->fileNote = desc.note;
        state->modelsDir = findModelsDir(scenePath);
        state->modelNames = listObjModels(state->modelsDir);
        if (dump) {
            state->sppBatch = 1;
            state->renderBatch();
            writePPM(state->film, "build/gui/lens.ppm", true);
            return 0;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        DebugView *view = [[DebugView alloc] initWithState:state];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 720, 640)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
            backing:NSBackingStoreBuffered
            defer:NO];
        window.title = @"焦散透镜";
        window.contentView = view;
        window.releasedWhenClosed = NO;
        window.delegate = view;
        [window center];
        [window makeKeyAndOrderFront:nil];
        [NSApp activate];
        [NSApp run];
    }
    return 0;
}

