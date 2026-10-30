// Cross-platform window for the caustic lens scene: GLFW + OpenGL + Dear ImGui.
// Shares all platform-independent logic with the macOS AppKit version through
// debug_gui_core.hpp.
#include "debug_gui_core.hpp"

#include <GLFW/glfw3.h>
#include <GL/gl.h>
#include <GL/glext.h>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

const char *kChineseFontPaths[] = {
    "/mnt/c/Windows/Fonts/msyh.ttc",
    "/mnt/c/Windows/Fonts/msyh.ttf",
    "/System/Library/Fonts/PingFang.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
};

struct Ui {
    std::shared_ptr<AppState> state;

    GLuint texture = 0;
    int texW = 0;
    int texH = 0;

    std::vector<uint8_t> pixels;
    GizmoFrame gizmo;
    int imgW = 0;
    int imgH = 0;
    int spp = 0;
    int batch = 1;
    ViewMode view = ViewMode::Render;
    bool clay = false;
    std::string note;
    std::atomic<bool> hasFrame { false };

    std::mutex frameMutex;

    int modelIndex = 0;
    bool editModeUi = false;
    bool cameraDrag = false;
    bool gizmoMiss = false;
    bool wantClose = false;

    bool uploadDirty = false;
    std::vector<uint8_t> uploadPixels;
    int uploadW = 0;
    int uploadH = 0;
};

Ui &ui() {
    static Ui instance;
    return instance;
}

void wake() {
    ui().state->inputEpoch.fetch_add(1);
    ui().state->awake.store(true);
}

void setHeld(uint32_t bit, bool down) {
    if (down) {
        ui().state->held.fetch_or(bit);
        wake();
    } else {
        ui().state->held.fetch_and(~bit);
    }
}

// Copy the newest frame out of AppState; safe to call from the render thread.
void publishFrame() {
    Ui &u = ui();
    AppState &state = *u.state;
    std::lock_guard<std::mutex> lock(state.imageMutex);
    if (state.rgba.empty() || state.shownW < 1 || state.shownH < 1) return;
    std::lock_guard<std::mutex> uiLock(u.frameMutex);
    u.pixels = state.rgba;
    u.gizmo = state.gizmoFrame;
    u.imgW = state.shownW;
    u.imgH = state.shownH;
    u.spp = state.shownSpp;
    u.batch = state.shownBatch;
    u.view = state.shownView;
    u.clay = state.shownClay;
    u.note = state.shownNote;
    u.hasFrame.store(true);
}

void renderWorker() {
    AppState &state = *ui().state;
    while (state.running.load()) {
        if (!state.awake.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        state.renderBatch();
        publishFrame();
    }
}

// Window coordinates -> film pixel. The film's first scanline is the top row,
// so V is flipped relative to screen coordinates.
bool filmPixel(float mouseX, float mouseY, const ImVec2 &origin, const ImVec2 &size, glm::vec2 &pixel) {
    Ui &u = ui();
    std::lock_guard<std::mutex> lock(u.frameMutex);
    if (u.imgW < 1 || u.imgH < 1 || size.x < 1 || size.y < 1) return false;
    const float x = glm::clamp((mouseX - origin.x) / size.x, 0.f, 1.f);
    const float y = glm::clamp(1.f - (mouseY - origin.y) / size.y, 0.f, 1.f);
    pixel = { x * u.imgW, y * u.imgH };
    return true;
}

void ensureTexture(int w, int h) {
    Ui &u = ui();
    if (u.texture == 0) {
        glGenTextures(1, &u.texture);
        glBindTexture(GL_TEXTURE_2D, u.texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        u.texW = 0;
        u.texH = 0;
    }
    glBindTexture(GL_TEXTURE_2D, u.texture);
    if (w != u.texW || h != u.texH) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, u.uploadPixels.data());
        u.texW = w;
        u.texH = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, u.uploadPixels.data());
    }
}

// Pull the newest frame onto the GUI side and (re)upload the GL texture.
void refresh() {
    Ui &u = ui();
    if (!u.hasFrame.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lock(u.frameMutex);
        u.uploadPixels = std::move(u.pixels);
        u.pixels.clear();
        u.uploadW = u.imgW;
        u.uploadH = u.imgH;
    }
    if (u.uploadPixels.size() < static_cast<size_t>(u.uploadW) * u.uploadH * 4) return;
    if (u.clay) {
        const int activeAxis = u.state->gizmoDragging ? u.state->gizmoAxis : -1;
        drawGizmo(u.uploadPixels, u.uploadW, u.uploadH, u.gizmo, activeAxis);
    }
    ensureTexture(u.uploadW, u.uploadH);
}

std::string captionText() {
    Ui &u = ui();
    std::lock_guard<std::mutex> lock(u.frameMutex);
    if (u.clay) return "编辑态";
    return u.view == ViewMode::Normal ? "法线" : "渲染态";
}

std::string statusLine() {
    Ui &u = ui();
    std::lock_guard<std::mutex> lock(u.frameMutex);
    char buffer[512];
    const std::string extra = u.note.empty() ? "" : "    " + u.note;
    if (u.clay) {
        std::snprintf(buffer, sizeof(buffer),
                      "编辑态%s\n拖箭头平移，拖圆环旋转，拖端点方块缩放。空白处拖拽转相机   WASD 移动   滚轮变焦   松开后写入场景 JSON",
                      extra.c_str());
    } else {
        std::snprintf(buffer, sizeof(buffer),
                      "spp %d    每轮 %d    %dx%d    %s%s\n拖拽旋转   WASD 移动   空格/Shift 升降   滚轮变焦   开关切到编辑态   V 法线   1/2/3 分辨率   -/= 每轮采样   R 重置   P 保存   Esc 退出",
                      u.spp, u.batch, u.imgW, u.imgH, viewName(u.view, u.clay), extra.c_str());
    }
    return std::string(buffer);
}

std::string windowTitle() {
    Ui &u = ui();
    std::lock_guard<std::mutex> lock(u.frameMutex);
    char buffer[128];
    if (u.clay) std::snprintf(buffer, sizeof(buffer), "焦散透镜  编辑态");
    else std::snprintf(buffer, sizeof(buffer), "焦散透镜  spp %d", u.spp);
    return std::string(buffer);
}

void applyModelSelection(int index) {
    Ui &u = ui();
    AppState &state = *u.state;
    const std::vector<std::string> &names = state.modelNames;
    std::string name;
    if (!names.empty()) name = names[static_cast<size_t>(std::min<int>(index, static_cast<int>(names.size()) - 1))];
    else name = state.currentModel;
    {
        std::lock_guard<std::mutex> lock(state.inputMutex);
        state.pendingModel = name;
        state.note = std::string("正在读取 ") + name;
    }
    state.meshDirty.store(true);
    state.clayEpoch.fetch_add(1);
    wake();
}

void applyEditMode(bool clay) {
    Ui &u = ui();
    AppState &state = *u.state;
    {
        std::lock_guard<std::mutex> lock(state.inputMutex);
        state.editMode = clay;
        state.reset = true;
        state.note = clay ? formatTrs(state.meshTranslate, state.meshRotate, state.meshScale) : state.sceneNote;
    }
    state.clayEpoch.fetch_add(1);
    wake();
}

void requestSave() {
    AppState &state = *ui().state;
    std::lock_guard<std::mutex> lock(state.inputMutex);
    state.save = true;
    wake();
}

void requestReset() {
    AppState &state = *ui().state;
    std::lock_guard<std::mutex> lock(state.inputMutex);
    state.reset = true;
    wake();
}

void toggleView() {
    AppState &state = *ui().state;
    std::lock_guard<std::mutex> lock(state.inputMutex);
    if (state.editMode) return;
    state.view = state.view == ViewMode::Render ? ViewMode::Normal : ViewMode::Render;
    state.reset = true;
    state.note.clear();
    wake();
}

void requestResolution(int w, int h) {
    AppState &state = *ui().state;
    std::lock_guard<std::mutex> lock(state.inputMutex);
    state.pendingW = w;
    state.pendingH = h;
    state.note.clear();
    wake();
}

void scaleBatch(bool up) {
    AppState &state = *ui().state;
    std::lock_guard<std::mutex> lock(state.inputMutex);
    if (up) state.sppBatch = std::min(8, state.sppBatch * 2);
    else state.sppBatch = std::max(1, state.sppBatch / 2);
    wake();
}

void keyCallback(GLFWwindow *window, int key, int scancode, int action, int mods) {
    (void)scancode;
    (void)mods;
    if (action == GLFW_REPEAT) return;
    if (ImGui::GetIO().WantCaptureKeyboard) return;
    const bool down = action == GLFW_PRESS;
    switch (key) {
    case GLFW_KEY_W: setHeld(KeyW, down); return;
    case GLFW_KEY_A: setHeld(KeyA, down); return;
    case GLFW_KEY_S: setHeld(KeyS, down); return;
    case GLFW_KEY_D: setHeld(KeyD, down); return;
    case GLFW_KEY_SPACE:
    case GLFW_KEY_UP: setHeld(KeyUp, down); return;
    case GLFW_KEY_LEFT_SHIFT:
    case GLFW_KEY_RIGHT_SHIFT:
    case GLFW_KEY_DOWN: setHeld(KeyDown, down); return;
    default: break;
    }
    if (!down) return;
    switch (key) {
    case GLFW_KEY_P: requestSave(); return;
    case GLFW_KEY_R: requestReset(); return;
    case GLFW_KEY_V: toggleView(); return;
    case GLFW_KEY_1: requestResolution(360, 270); return;
    case GLFW_KEY_2: requestResolution(480, 360); return;
    case GLFW_KEY_3: requestResolution(640, 480); return;
    case GLFW_KEY_MINUS: scaleBatch(false); return;
    case GLFW_KEY_EQUAL: scaleBatch(true); return;
    case GLFW_KEY_ESCAPE:
        ui().state->running.store(false);
        ui().wantClose = true;
        glfwSetWindowShouldClose(window, GLFW_TRUE);
        return;
    default: break;
    }
}

void scrollCallback(GLFWwindow *window, double xOffset, double yOffset) {
    (void)window;
    (void)xOffset;
    if (ImGui::GetIO().WantCaptureMouse) return;
    AppState &state = *ui().state;
    std::lock_guard<std::mutex> lock(state.inputMutex);
    state.zoomDelta += static_cast<float>(yOffset) * 0.15f;
    wake();
}

void closeCallback(GLFWwindow *window) {
    (void)window;
    ui().state->running.store(false);
    ui().wantClose = true;
}

void buildUi() {
    Ui &u = ui();
    const ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("焦散透镜", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

    // Model picker
    const std::vector<std::string> &names = u.state->modelNames;
    if (!names.empty()) {
        std::vector<const char *> items;
        items.reserve(names.size());
        for (const auto &name : names) items.push_back(name.c_str());
        ImGui::SetNextItemWidth(280);
        if (ImGui::Combo("模型", &u.modelIndex, items.data(), static_cast<int>(items.size()))) {
            applyModelSelection(u.modelIndex);
        }
    } else {
        ImGui::Text("模型: %s", u.state->currentModel.c_str());
    }

    // Edit mode toggle
    if (ImGui::Checkbox("编辑态", &u.editModeUi)) applyEditMode(u.editModeUi);
    ImGui::SameLine();
    ImGui::TextDisabled("(拖 gizmo 直接改网格，松开写回场景 JSON)");

    ImGui::Text("%s", captionText().c_str());
    ImGui::TextWrapped("%s", statusLine().c_str());
    ImGui::Separator();

    // Image
    if (u.texture != 0 && u.uploadW > 0 && u.uploadH > 0) {
        const float avail = ImGui::GetContentRegionAvail().x;
        const float aspect = static_cast<float>(u.uploadH) / static_cast<float>(u.uploadW);
        float width = avail;
        float height = width * aspect;
        const float maxHeight = ImGui::GetContentRegionAvail().y;
        if (height > maxHeight && maxHeight > 0) {
            height = maxHeight;
            width = height / aspect;
        }
        ImGui::SetCursorPosX((ImGui::GetWindowSize().x - width) * 0.5f);
        const ImVec2 cursor = ImGui::GetCursorPos();
        ImGui::Image(reinterpret_cast<ImTextureID>(static_cast<intptr_t>(u.texture)), ImVec2(width, height));
        const ImVec2 origin = ImGui::GetItemRectMin();
        const ImVec2 size = ImGui::GetItemRectSize();
        (void)cursor;

        // Mouse interaction over the image
        const bool hovered = ImGui::IsItemHovered();
        if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            glm::vec2 pixel;
            if (filmPixel(io.MousePos.x, io.MousePos.y, origin, size, pixel) && u.state->beginGizmo(pixel)) {
                u.gizmoMiss = false;
            } else {
                u.gizmoMiss = true;
                u.cameraDrag = true;
            }
        }
        if (u.state->gizmoDragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (io.MouseDelta.x != 0.f || io.MouseDelta.y != 0.f) {
                glm::vec2 pixel;
                if (filmPixel(io.MousePos.x, io.MousePos.y, origin, size, pixel)) {
                    u.state->dragGizmo(pixel);
                    wake();
                }
            }
        }
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            if (u.state->gizmoDragging) {
                u.state->endGizmo();
                wake();
            }
            u.cameraDrag = false;
            u.gizmoMiss = false;
        }
        if (u.cameraDrag && !u.state->gizmoDragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (io.MouseDelta.x != 0.f || io.MouseDelta.y != 0.f) {
                std::lock_guard<std::mutex> lock(u.state->inputMutex);
                u.state->turnX += io.MouseDelta.x;
                u.state->turnY += io.MouseDelta.y;
                wake();
            }
        }
    } else {
        ImGui::Text("正在渲染第一帧…");
    }

    ImGui::End();
}

std::string readTextFile(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// 场景 JSON 里写死的网格路径可能不在本机（例如 Models/output-Kushiro0.2.obj）。
// 这里复制一份场景并把 "path" 换成模型目录里的第一个 obj，保证窗口能开起来。
std::filesystem::path patchSceneMesh(const std::filesystem::path &scenePath, const std::filesystem::path &modelsDir) {
    const std::string text = readTextFile(scenePath);
    if (text.empty()) return scenePath;
    const std::string key = "\"path\"";
    const size_t keyPos = text.find(key);
    if (keyPos == std::string::npos) return scenePath;
    const size_t open = text.find('"', keyPos + key.size());
    if (open == std::string::npos) return scenePath;
    const size_t close = text.find('"', open + 1);
    if (close == std::string::npos) return scenePath;
    const std::string raw = text.substr(open + 1, close - open - 1);
    if (raw.empty() || std::filesystem::exists(raw)) return scenePath;

    const std::vector<std::string> names = listObjModels(modelsDir);
    if (names.empty()) return scenePath;

    std::string patched = text;
    const std::string replacement = (modelsDir / names.front()).string();
    patched.replace(open + 1, close - open - 1, replacement);

    std::filesystem::create_directories("build/gui");
    const std::filesystem::path output = "build/gui/fallback-scene.json";
    std::ofstream out(output, std::ios::binary);
    out << patched;
    out.close();
    std::cerr << "场景网格 " << raw << " 不在本机，改用 " << replacement << "\n";
    return output;
}

int runWindow() {
    Ui &u = ui();
    if (!glfwInit()) {
        std::cerr << "glfwInit 失败\n";
        return 1;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    GLFWwindow *window = glfwCreateWindow(900, 780, "焦散透镜", nullptr, nullptr);
    if (!window) {
        std::cerr << "glfwCreateWindow 失败\n";
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    glfwSetWindowUserPointer(window, &u);
    glfwSetKeyCallback(window, keyCallback);
    glfwSetScrollCallback(window, scrollCallback);
    glfwSetWindowCloseCallback(window, closeCallback);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr; // 不在工程目录里写 imgui.ini
    bool fontLoaded = false;
    for (const char *path : kChineseFontPaths) {
        if (io.Fonts->AddFontFromFileTTF(path, 16.f, nullptr, io.Fonts->GetGlyphRangesChineseFull()) != nullptr) {
            fontLoaded = true;
            break;
        }
    }
    if (!fontLoaded) io.Fonts->AddFontDefault();
    ImGui::StyleColorsDark();
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    std::thread worker(renderWorker);

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        refresh();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        buildUi();
        ImGui::Render();

        int displayW = 0;
        int displayH = 0;
        glfwGetFramebufferSize(window, &displayW, &displayH);
        glViewport(0, 0, displayW, displayH);
        glClearColor(0.06f, 0.06f, 0.07f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);

        const std::string title = windowTitle();
        glfwSetWindowTitle(window, title.c_str());
    }

    u.state->running.store(false);
    worker.join();

    if (u.texture != 0) glDeleteTextures(1, &u.texture);
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    const bool dump = argc > 1 && std::string(argv[1]) == "--dump";
    std::filesystem::path scenePath;
    if (!dump && argc > 1) scenePath = argv[1];
    if (scenePath.empty()) scenePath = findSceneJson();
    if (scenePath.empty()) {
        std::cerr << "找不到场景 JSON renderer/Scenes/caustics-lens.json\n";
        return 1;
    }
    const std::filesystem::path modelsDir = findModelsDir(scenePath);
    scenePath = patchSceneMesh(scenePath, modelsDir);

    SceneDesc desc;
    try {
        desc = loadSceneDesc(scenePath);
    } catch (const std::exception &error) {
        std::cerr << error.what() << "\n";
        return 1;
    }
    std::filesystem::path meshPath = desc.meshPath;
    if (!std::filesystem::exists(meshPath)) {
        const std::vector<std::string> fallbackNames = listObjModels(modelsDir);
        if (fallbackNames.empty()) {
            std::cerr << "找不到网格：" << meshPath << "（模型目录为空：" << modelsDir << "）\n";
            return 1;
        }
        meshPath = modelsDir / fallbackNames.front();
        std::cerr << "场景网格 " << desc.meshPath << " 不存在，改用 " << meshPath << "\n";
    }

    auto triangles = loadObjTriangles(meshPath, static_cast<size_t>(std::max(0, desc.triMax)));
    if (triangles.empty()) {
        std::cerr << "透镜网格没有三角形：" << meshPath << "\n";
        return 1;
    }
    std::cerr << "场景 " << scenePath << "\n网格 " << meshPath << "  " << triangles.size() << " 面\n";

    std::filesystem::create_directories("build/gui");

    Ui &u = ui();
    u.state = std::make_shared<AppState>(360, 270, desc, std::move(triangles));
    u.state->catalog = std::move(desc.catalog);
    u.state->fallback = std::move(desc.fallback);
    u.state->sceneJson = scenePath;
    u.state->fileNote = desc.note;
    u.state->modelsDir = modelsDir;
    u.state->modelNames = listObjModels(modelsDir);
    if (!u.state->modelNames.empty()) u.state->currentModel = meshPath.filename().string();

    if (dump) {
        u.state->sppBatch = 1;
        u.state->renderBatch();
        writePPM(u.state->film, "build/gui/lens.ppm", true);
        return 0;
    }

    const auto &names = u.state->modelNames;
    for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == u.state->currentModel) u.modelIndex = static_cast<int>(i);
    }
    u.editModeUi = u.state->editMode;

    return runWindow();
}
