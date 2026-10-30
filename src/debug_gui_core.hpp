#pragma once
// 从 debug_gui.mm 抽出的平台无关核心：场景解析、渲染状态机、Gizmo 数学、像素打包。
// macOS 的 debug_gui.mm 与跨平台的 debug_gui_glfw.cpp 共用本文件，请勿在此引入任何
// Objective-C / AppKit 头文件。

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
#include <thread>
#include <vector>

namespace {

enum KeyBit : uint32_t {
    KeyW = 1u << 0,
    KeyA = 1u << 1,
    KeyS = 1u << 2,
    KeyD = 1u << 3,
    KeyUp = 1u << 4,
    KeyDown = 1u << 5,
};

enum class ViewMode { Render, Normal };

const char *viewName(ViewMode mode, bool edit) {
    if (edit) return "编辑态";
    return mode == ViewMode::Normal ? "法线" : "渲染态";
}

struct Json {
    enum class Type { Null, Num, Str, Bool, Arr, Obj };
    Type type = Type::Null;
    double num = 0;
    bool boolean = false;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;

    const Json *find(const std::string &key) const {
        for (const auto &entry : obj) {
            if (entry.first == key) return &entry.second;
        }
        return nullptr;
    }
    const Json &need(const std::string &key) const {
        const Json *value = find(key);
        if (!value) throw std::runtime_error("场景 JSON 缺少 " + key);
        return *value;
    }
    glm::vec3 vec3(const std::string &key) const {
        const Json &value = need(key);
        if (value.arr.size() != 3) throw std::runtime_error(key + " 需要 3 个数");
        return { static_cast<float>(value.arr[0].num), static_cast<float>(value.arr[1].num), static_cast<float>(value.arr[2].num) };
    }
    glm::vec3 vec3Or(const std::string &key, const glm::vec3 &fallback) const {
        return find(key) ? vec3(key) : fallback;
    }
    float number(const std::string &key) const { return static_cast<float>(need(key).num); }
    float numberOr(const std::string &key, float fallback) const {
        const Json *value = find(key);
        return value ? static_cast<float>(value->num) : fallback;
    }
    int integerOr(const std::string &key, int fallback) const {
        const Json *value = find(key);
        return value ? static_cast<int>(value->num) : fallback;
    }
    const std::string &text(const std::string &key) const { return need(key).str; }
};

struct JsonParser {
    explicit JsonParser(const std::string &text) : text(text) {}

    Json parse() {
        Json value = parseValue();
        skip();
        if (i != text.size()) throw std::runtime_error("场景 JSON 后面还有多余内容");
        return value;
    }

    void skip() {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    }
    char peek() { skip(); return i < text.size() ? text[i] : 0; }
    char get() { skip(); if (i >= text.size()) throw std::runtime_error("场景 JSON 意外结束"); return text[i++]; }

    Json parseValue() {
        const char c = peek();
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') return parseString();
        if (c == 't' || c == 'f') return parseBool();
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parseNumber();
        throw std::runtime_error("场景 JSON 有无法识别的值");
    }
    Json parseObject() {
        get();
        Json value;
        value.type = Json::Type::Obj;
        if (peek() == '}') { get(); return value; }
        while (true) {
            Json key = parseString();
            if (get() != ':') throw std::runtime_error("场景 JSON 对象缺少冒号");
            value.obj.emplace_back(key.str, parseValue());
            const char next = get();
            if (next == '}') return value;
            if (next != ',') throw std::runtime_error("场景 JSON 对象缺少逗号");
        }
    }
    Json parseArray() {
        get();
        Json value;
        value.type = Json::Type::Arr;
        if (peek() == ']') { get(); return value; }
        while (true) {
            value.arr.push_back(parseValue());
            const char next = get();
            if (next == ']') return value;
            if (next != ',') throw std::runtime_error("场景 JSON 数组缺少逗号");
        }
    }
    Json parseString() {
        if (get() != '"') throw std::runtime_error("场景 JSON 缺少字符串");
        Json value;
        value.type = Json::Type::Str;
        while (i < text.size() && text[i] != '"') {
            if (text[i] == '\\') {
                ++i;
                if (i >= text.size()) break;
            }
            value.str.push_back(text[i++]);
        }
        if (i >= text.size() || text[i] != '"') throw std::runtime_error("场景 JSON 字符串没有结束");
        ++i;
        return value;
    }
    Json parseNumber() {
        skip();
        const size_t begin = i;
        if (text[i] == '-') ++i;
        while (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) || text[i] == '.' || text[i] == 'e' || text[i] == 'E' || text[i] == '+' || text[i] == '-')) ++i;
        Json value;
        value.type = Json::Type::Num;
        value.num = std::stod(text.substr(begin, i - begin));
        return value;
    }
    Json parseBool() {
        Json value;
        value.type = Json::Type::Bool;
        if (text.compare(i, 4, "true") == 0) { value.boolean = true; i += 4; return value; }
        if (text.compare(i, 5, "false") == 0) { value.boolean = false; i += 5; return value; }
        throw std::runtime_error("场景 JSON 布尔值无效");
    }

    const std::string &text;
    size_t i = 0;
};

struct MeshEntry {
    std::string name;
    std::filesystem::path path;
    int triMax = 0;
    glm::vec3 scale { 1.f };
    glm::vec3 rotate { 0.f };
    glm::vec3 translate { 0.f };
    float eta = 1.55f;
    float rough = 0.f;
    glm::vec3 albedo { 0.98f };
    glm::vec3 eye { 0.f };
    glm::vec3 target { 0.f, 0.f, -1.f };
    float fov = 45.f;
    glm::vec3 beamDir { 0.f, 0.f, -1.f };
    glm::vec3 beamOrigin { 0.f, 0.f, 0.25f };
    glm::vec2 beamHalf { 0.49f };
    int beamRays = 256;
    glm::vec3 beamPoint { 0.f, 0.f, 0.55f };
    glm::vec3 beamNormal { 0.f, 0.f, -1.f };
    float beamRadius = 0.52f;
    glm::vec3 beamAlbedo { 1.f, 0.97f, 0.88f };
    glm::vec3 wallPoint { 0.f, 0.f, -6.f };
    glm::vec3 wallNormal { 0.f, 0.f, 1.f };
    float wallRadius = 2.4f;
    glm::vec3 wallAlbedo { 0.74f };
    float mapHalf = 1.4f;
    int bins = 256;
    std::string note;
};

struct SceneDesc {
    std::string note;
    glm::vec3 eye { 0.f };
    glm::vec3 target { 0.f, 0.f, -1.f };
    float fov = 45.f;
    std::filesystem::path meshPath;
    int triMax = 0;
    glm::vec3 meshScale { 1.f };
    glm::vec3 meshRotate { 0.f };
    glm::vec3 meshTranslate { 0.f };
    float eta = 1.55f;
    float rough = 0.f;
    glm::vec3 glassAlbedo { 0.98f };
    glm::vec3 beamDir { 0.f, 0.f, -1.f };
    glm::vec3 beamOrigin { 0.f, 0.f, 0.25f };
    glm::vec2 beamHalf { 0.49f };
    int beamRays = 256;
    glm::vec3 beamPoint { 0.f, 0.f, 0.55f };
    glm::vec3 beamNormal { 0.f, 0.f, -1.f };
    float beamRadius = 0.52f;
    glm::vec3 beamAlbedo { 1.f, 0.97f, 0.88f };
    glm::vec3 wallPoint { 0.f, 0.f, -6.f };
    glm::vec3 wallNormal { 0.f, 0.f, 1.f };
    float wallRadius = 2.4f;
    glm::vec3 wallAlbedo { 0.74f };
    float mapHalf = 1.4f;
    int bins = 256;
    std::vector<MeshEntry> catalog;
    MeshEntry fallback;
};

glm::vec3 shadeWhite(const Camera &camera, const Scene &scene, const glm::ivec2 &pixel, const glm::vec3 &towardLight) {
    auto hit = scene.intersect(camera.generateRay(pixel));
    if (!hit.has_value()) return { 0.17f, 0.18f, 0.19f };
    const glm::vec3 normal = glm::normalize(hit->normal);
    const float shade = 0.28f + 0.72f * std::abs(glm::dot(normal, glm::normalize(towardLight)));
    return { shade, shade, shade };
}

std::vector<Triangle> loadObjTriangles(const std::filesystem::path &filename, size_t maxTriangles) {
    std::ifstream in(filename);
    std::vector<glm::vec3> verts;
    std::vector<std::array<int, 3>> faces;
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() < 3 || line[0] == '#') continue;
        if (line[0] == 'v' && line[1] == ' ') {
            float x = 0, y = 0, z = 0;
            if (std::sscanf(line.c_str() + 2, "%f %f %f", &x, &y, &z) == 3) {
                verts.emplace_back(x, y, z);
            }
        } else if (line[0] == 'f' && line[1] == ' ') {
            std::istringstream tokens(line.substr(2));
            std::vector<int> idx;
            std::string token;
            while (tokens >> token) {
                const int slash = static_cast<int>(token.find('/'));
                const int raw = std::stoi(slash == static_cast<int>(std::string::npos) ? token : token.substr(0, slash));
                int id = raw > 0 ? raw - 1 : static_cast<int>(verts.size()) + raw;
                if (id >= 0) idx.push_back(id);
            }
            for (size_t k = 1; k + 1 < idx.size(); ++k) {
                faces.push_back({ idx[0], idx[k], idx[k + 1] });
            }
        }
    }
    size_t step = 1;
    if (maxTriangles > 0 && faces.size() > maxTriangles) {
        step = (faces.size() + maxTriangles - 1) / maxTriangles;
    }
    std::vector<Triangle> triangles;
    triangles.reserve(faces.size() / step + 1);
    for (size_t i = 0; i < faces.size(); i += step) {
        const auto &face = faces[i];
        if (face[0] < 0 || face[1] < 0 || face[2] < 0) continue;
        if (static_cast<size_t>(face[0]) >= verts.size() ||
            static_cast<size_t>(face[1]) >= verts.size() ||
            static_cast<size_t>(face[2]) >= verts.size()) continue;
        triangles.emplace_back(verts[face[0]], verts[face[1]], verts[face[2]]);
    }
    return triangles;
}

glm::vec3 tonemap(glm::vec3 c, bool reinhard) {
    c = glm::max(c, glm::vec3(0));
    if (reinhard) {
        c = c / (glm::vec3(1) + c);
    }
    return glm::pow(c, glm::vec3(1.f / 2.2f));
}

void writeRGBA(const Film &film, std::vector<uint8_t> &out, bool reinhard) {
    const size_t w = film.getWidth();
    const size_t h = film.getHeight();
    out.resize(w * h * 4);
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            auto pixel = film.getPixel(x, y);
            glm::vec3 c(0);
            if (pixel.sample_count > 0) {
                c = pixel.color / static_cast<float>(pixel.sample_count);
            }
            c = tonemap(c, reinhard);
            const size_t i = (y * w + x) * 4;
            out[i + 0] = static_cast<uint8_t>(glm::clamp(c.r, 0.f, 1.f) * 255);
            out[i + 1] = static_cast<uint8_t>(glm::clamp(c.g, 0.f, 1.f) * 255);
            out[i + 2] = static_cast<uint8_t>(glm::clamp(c.b, 0.f, 1.f) * 255);
            out[i + 3] = 255;
        }
    }
}

void writePPM(const Film &film, const std::filesystem::path &path, bool reinhard) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary);
    const size_t w = film.getWidth();
    const size_t h = film.getHeight();
    f << "P6\n" << w << " " << h << "\n255\n";
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            auto pixel = film.getPixel(x, y);
            glm::vec3 c(0);
            if (pixel.sample_count > 0) {
                c = pixel.color / static_cast<float>(pixel.sample_count);
            }
            c = tonemap(c, reinhard);
            uint8_t rgb[3] = {
                static_cast<uint8_t>(glm::clamp(c.r, 0.f, 1.f) * 255),
                static_cast<uint8_t>(glm::clamp(c.g, 0.f, 1.f) * 255),
                static_cast<uint8_t>(glm::clamp(c.b, 0.f, 1.f) * 255),
            };
            f.write(reinterpret_cast<char *>(rgb), 3);
        }
    }
}

enum class GizmoPart { None, Translate, Rotate, Scale };

struct GizmoFrame {
    bool valid = false;
    int width = 0;
    int height = 0;
    glm::vec3 camPos { 0.f };
    glm::mat4 worldFromClip { 1.f };
    glm::mat4 clipFromWorld { 1.f };
    glm::vec3 origin { 0.f };
    glm::vec3 axis[3] {};
    float axisLen = 0.3f;
    glm::vec3 translate { 0.f };
    glm::vec3 rotate { 0.f };
    glm::vec3 scale { 1.f };
    glm::vec2 originPx { 0.f };
    glm::vec2 tipPx[3] {};
    bool tipOn[3] {};
    glm::vec2 ringPx[3][48] {};
    bool ringOn[3][48] {};
};

glm::mat4 objectRotation(const glm::vec3 &degrees) {
    glm::mat4 rotation(1.f);
    rotation = glm::rotate(rotation, glm::radians(degrees.z), glm::vec3(0.f, 0.f, 1.f));
    rotation = glm::rotate(rotation, glm::radians(degrees.y), glm::vec3(0.f, 1.f, 0.f));
    rotation = glm::rotate(rotation, glm::radians(degrees.x), glm::vec3(1.f, 0.f, 0.f));
    return rotation;
}

glm::vec3 eulerFromRotation(const glm::mat4 &rotation) {
    const float sy = glm::clamp(rotation[2][0], -1.f, 1.f);
    const float ry = std::asin(sy);
    float rx = 0.f;
    float rz = 0.f;
    if (std::abs(sy) < 0.9999f) {
        rx = std::atan2(-rotation[2][1], rotation[2][2]);
        rz = std::atan2(-rotation[1][0], rotation[0][0]);
    } else {
        rx = std::atan2(rotation[1][2], rotation[1][1]);
    }
    return glm::degrees(glm::vec3(rx, ry, rz));
}

bool projectPoint(const GizmoFrame &frame, const glm::vec3 &world, glm::vec2 &pixel) {
    const glm::vec4 clip = frame.clipFromWorld * glm::vec4(world, 1.f);
    if (clip.w <= 1e-4f) return false;
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    pixel.x = (ndc.x * 0.5f + 0.5f) * static_cast<float>(frame.width);
    pixel.y = (0.5f - ndc.y * 0.5f) * static_cast<float>(frame.height);
    return true;
}

Ray rayFromPixel(const GizmoFrame &frame, const glm::vec2 &pixel) {
    const float x = pixel.x / static_cast<float>(std::max(frame.width, 1)) * 2.f - 1.f;
    const float y = (1.f - pixel.y / static_cast<float>(std::max(frame.height, 1))) * 2.f - 1.f;
    const glm::vec4 world = frame.worldFromClip * glm::vec4(x, y, 0.f, 1.f);
    const glm::vec3 point = glm::vec3(world) / world.w;
    return { frame.camPos, glm::normalize(point - frame.camPos) };
}

bool axisClosest(const glm::vec3 &origin, const glm::vec3 &axis, const Ray &ray, float &t) {
    const glm::vec3 gap = origin - ray.origin;
    const float b = glm::dot(axis, ray.direction);
    const float c = glm::dot(ray.direction, ray.direction);
    const float d = glm::dot(axis, gap);
    const float e = glm::dot(ray.direction, gap);
    const float denom = c - b * b;
    if (std::abs(denom) < 1e-6f) return false;
    t = (b * e - c * d) / denom;
    return true;
}

bool planeHit(const glm::vec3 &origin, const glm::vec3 &normal, const Ray &ray, glm::vec3 &hit) {
    const float denom = glm::dot(ray.direction, normal);
    if (std::abs(denom) < 1e-5f) return false;
    const float t = glm::dot(origin - ray.origin, normal) / denom;
    if (t <= 0.f) return false;
    hit = ray.origin + ray.direction * t;
    return true;
}

float signedAngle(const glm::vec3 &axis, const glm::vec3 &from, const glm::vec3 &to) {
    return std::atan2(glm::dot(axis, glm::cross(from, to)), glm::dot(from, to));
}

float segmentDistance(const glm::vec2 &point, const glm::vec2 &a, const glm::vec2 &b) {
    const glm::vec2 edge = b - a;
    const float length2 = glm::dot(edge, edge);
    if (length2 < 1e-6f) return glm::length(point - a);
    const float h = glm::clamp(glm::dot(point - a, edge) / length2, 0.f, 1.f);
    return glm::length(point - (a + edge * h));
}

bool hitGizmo(const GizmoFrame &frame, const glm::vec2 &pixel, GizmoPart &part, int &axis) {
    part = GizmoPart::None;
    axis = -1;
    if (!frame.valid) return false;
    float best = 1e9f;
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 48; ++k) {
            if (!frame.ringOn[i][k] || !frame.ringOn[i][(k + 1) % 48]) continue;
            const float distance = segmentDistance(pixel, frame.ringPx[i][k], frame.ringPx[i][(k + 1) % 48]);
            if (distance < 7.f && distance < best) {
                best = distance;
                part = GizmoPart::Rotate;
                axis = i;
            }
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!frame.tipOn[i]) continue;
        const glm::vec2 end = frame.originPx + (frame.tipPx[i] - frame.originPx) * 0.82f;
        const float distance = segmentDistance(pixel, frame.originPx, end);
        if (distance < 7.f && distance < best) {
            best = distance;
            part = GizmoPart::Translate;
            axis = i;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!frame.tipOn[i]) continue;
        const float distance = glm::length(pixel - frame.tipPx[i]);
        if (distance < 11.f && distance < best) {
            best = distance;
            part = GizmoPart::Scale;
            axis = i;
        }
    }
    return part != GizmoPart::None;
}

void paint(std::vector<uint8_t> &pixels, int width, int height, int x, int y, glm::ivec3 color) {
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    const size_t index = (static_cast<size_t>(y) * width + x) * 4;
    pixels[index + 0] = static_cast<uint8_t>(color.r);
    pixels[index + 1] = static_cast<uint8_t>(color.g);
    pixels[index + 2] = static_cast<uint8_t>(color.b);
}

void paintDot(std::vector<uint8_t> &pixels, int width, int height, int x, int y, glm::ivec3 color) {
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx * dx + dy * dy > 2) continue;
            paint(pixels, width, height, x + dx, y + dy, color);
        }
    }
}

void paintLine(std::vector<uint8_t> &pixels, int width, int height, glm::vec2 a, glm::vec2 b, glm::ivec3 color) {
    int x0 = static_cast<int>(std::lround(a.x));
    int y0 = static_cast<int>(std::lround(a.y));
    const int x1 = static_cast<int>(std::lround(b.x));
    const int y1 = static_cast<int>(std::lround(b.y));
    const int dx = std::abs(x1 - x0);
    const int dy = -std::abs(y1 - y0);
    const int sx = x0 < x1 ? 1 : -1;
    const int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        paintDot(pixels, width, height, x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void drawGizmo(std::vector<uint8_t> &pixels, int width, int height, const GizmoFrame &frame, int activeAxis) {
    if (!frame.valid || width <= 0 || height <= 0) return;
    const glm::ivec3 colors[3] = { { 235, 70, 60 }, { 70, 210, 80 }, { 70, 130, 245 } };
    const glm::ivec3 hot { 255, 220, 70 };
    for (int i = 0; i < 3; ++i) {
        const glm::ivec3 color = i == activeAxis ? hot : colors[i];
        for (int k = 0; k < 48; ++k) {
            if (!frame.ringOn[i][k] || !frame.ringOn[i][(k + 1) % 48]) continue;
            paintLine(pixels, width, height, frame.ringPx[i][k], frame.ringPx[i][(k + 1) % 48], color);
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!frame.tipOn[i]) continue;
        const glm::ivec3 color = i == activeAxis ? hot : colors[i];
        const glm::vec2 shaft = frame.originPx + (frame.tipPx[i] - frame.originPx) * 0.82f;
        paintLine(pixels, width, height, frame.originPx, shaft, color);
        const int cx = static_cast<int>(std::lround(frame.tipPx[i].x));
        const int cy = static_cast<int>(std::lround(frame.tipPx[i].y));
        for (int y = cy - 4; y <= cy + 4; ++y) {
            for (int x = cx - 4; x <= cx + 4; ++x) paint(pixels, width, height, x, y, color);
        }
    }
    const int ox = static_cast<int>(std::lround(frame.originPx.x));
    const int oy = static_cast<int>(std::lround(frame.originPx.y));
    for (int y = oy - 2; y <= oy + 2; ++y) {
        for (int x = ox - 2; x <= ox + 2; ++x) paint(pixels, width, height, x, y, { 245, 245, 245 });
    }
}

std::string formatTrs(const glm::vec3 &translate, const glm::vec3 &rotate, const glm::vec3 &scale) {
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
        "平移 %.3f %.3f %.3f    旋转 %.1f %.1f %.1f    缩放 %.3f %.3f %.3f",
        translate.x, translate.y, translate.z,
        rotate.x, rotate.y, rotate.z,
        scale.x, scale.y, scale.z);
    return buffer;
}

struct AppState {
    AppState(int w, int h, const SceneDesc &desc, std::vector<Triangle> triangles)
        : lens(std::make_unique<Model>(std::move(triangles))),
          beam(desc.beamPoint, desc.beamNormal, desc.beamRadius),
          wall(desc.wallPoint, desc.wallNormal, desc.wallRadius),
          glass(desc.eta, desc.glassAlbedo, desc.rough, desc.rough),
          wallMat(desc.wallAlbedo),
          beamMat(desc.beamAlbedo),
          film(w, h),
          camera(film, desc.eye, desc.target, desc.fov),
          path(camera, scene),
          normals(camera, scene),
          beamDirection(glm::normalize(desc.beamDir)),
          beamOrigin(desc.beamOrigin),
          beamHalf(desc.beamHalf),
          beamRays(std::max(8, desc.beamRays)),
          mapHalf(std::max(1e-3f, desc.mapHalf)),
          causticBins(std::max(8, desc.bins)),
          wallAlbedo(desc.wallAlbedo),
          beamMatAlbedo(desc.beamAlbedo),
          meshScale(desc.meshScale),
          meshRotate(desc.meshRotate),
          meshTranslate(desc.meshTranslate),
          ior(desc.eta),
          triMax(std::max(0, desc.triMax)),
          currentModel(desc.meshPath.filename().string()) {
        mountLens();
        note = desc.note.empty() ? currentModel : desc.note;
        sceneNote = note;
    }

    void applyMesh(const MeshEntry &entry, std::vector<Triangle> triangles) {
        lens = std::make_unique<Model>(std::move(triangles));
        meshScale = entry.scale;
        meshRotate = entry.rotate;
        meshTranslate = entry.translate;
        ior = entry.eta;
        triMax = std::max(0, entry.triMax);
        beamDirection = glm::normalize(entry.beamDir);
        beamOrigin = entry.beamOrigin;
        beamHalf = entry.beamHalf;
        beamRays = std::max(8, entry.beamRays);
        mapHalf = std::max(1e-3f, entry.mapHalf);
        causticBins = std::max(8, entry.bins);
        wallAlbedo = entry.wallAlbedo;
        beamMatAlbedo = entry.beamAlbedo;
        beam = Plane(entry.beamPoint, entry.beamNormal, entry.beamRadius);
        wall = Plane(entry.wallPoint, entry.wallNormal, entry.wallRadius);
        camera.lookAt(entry.eye, entry.target, entry.fov);
        currentModel = entry.name;
        mountLens();
        std::lock_guard<std::mutex> lock(inputMutex);
        sceneNote = entry.note.empty() ? entry.name : entry.note;
        note = sceneNote;
    }

    void mountLens() {
        scene.clearShapes();
        scene.addShape(*lens, &glass, meshTranslate, meshScale, meshRotate);
        scene.addShape(beam, &beamMat);
        scene.addShape(wall, &wallMat);
        scene.build();
        caustic.clear();
        causticReady = false;
        clearFilm();
    }

    void consumePendingModel() {
        if (!meshDirty.load()) return;
        std::string name;
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            name = pendingModel;
            meshDirty.store(false);
        }
        if (name.empty() || name == currentModel) return;
        const MeshEntry *found = nullptr;
        for (const auto &entry : catalog) {
            if (entry.name == name) {
                found = &entry;
                break;
            }
        }
        MeshEntry entry = found ? *found : fallback;
        const std::filesystem::path path = found ? found->path : modelsDir / name;
        entry.name = name;
        entry.path = path;
        auto triangles = loadObjTriangles(path, static_cast<size_t>(std::max(0, entry.triMax)));
        if (triangles.empty()) {
            std::lock_guard<std::mutex> lock(inputMutex);
            note = "打不开 " + name;
            return;
        }
        applyMesh(entry, std::move(triangles));
    }

    void captureGizmo(GizmoFrame &frame) const {
        frame = {};
        frame.width = static_cast<int>(film.getWidth());
        frame.height = static_cast<int>(film.getHeight());
        frame.camPos = camera.eye();
        frame.worldFromClip = camera.worldFromClip();
        frame.clipFromWorld = camera.clipFromWorld();
        frame.origin = meshTranslate;
        frame.translate = meshTranslate;
        frame.rotate = meshRotate;
        frame.scale = meshScale;
        if (!projectPoint(frame, frame.origin, frame.originPx)) return;
        const glm::mat4 rotation = objectRotation(meshRotate);
        glm::vec3 view = frame.origin - frame.camPos;
        if (glm::dot(view, view) < 1e-8f) return;
        view = glm::normalize(view);
        const glm::vec3 side = glm::normalize(glm::cross(
            view, std::abs(view.y) < 0.9f ? glm::vec3(0.f, 1.f, 0.f) : glm::vec3(1.f, 0.f, 0.f)));
        glm::vec2 sidePx;
        const float probe = 0.25f;
        if (!projectPoint(frame, frame.origin + side * probe, sidePx)) return;
        const float pixelsPerUnit = glm::length(sidePx - frame.originPx) / probe;
        if (pixelsPerUnit < 1e-3f) return;
        frame.axisLen = 110.f / pixelsPerUnit;
        for (int i = 0; i < 3; ++i) {
            glm::vec3 local(0.f);
            local[i] = 1.f;
            frame.axis[i] = glm::normalize(glm::vec3(rotation * glm::vec4(local, 0.f)));
            frame.tipOn[i] = projectPoint(frame, frame.origin + frame.axis[i] * frame.axisLen, frame.tipPx[i]);
            const glm::vec3 u = frame.axis[(i + 1) % 3];
            const glm::vec3 v = frame.axis[(i + 2) % 3];
            const float radius = frame.axisLen * 0.62f;
            for (int k = 0; k < 48; ++k) {
                const float angle = static_cast<float>(k) / 48.f * 6.2831853f;
                const glm::vec3 point = frame.origin + (std::cos(angle) * u + std::sin(angle) * v) * radius;
                frame.ringOn[i][k] = projectPoint(frame, point, frame.ringPx[i][k]);
            }
        }
        frame.valid = true;
    }

    void rememberTransform() {
        MeshEntry *slot = nullptr;
        for (auto &entry : catalog) {
            if (entry.name == currentModel) slot = &entry;
        }
        if (!slot) {
            MeshEntry added = fallback;
            added.name = currentModel;
            added.path = modelsDir / currentModel;
            added.note = fileNote;
            catalog.push_back(std::move(added));
            slot = &catalog.back();
        }
        slot->translate = meshTranslate;
        slot->rotate = meshRotate;
        slot->scale = meshScale;
    }

    void writeSceneJson() {
        if (sceneJson.empty()) return;
        auto number = [](float value) {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%.4f", value);
            return std::string(buffer);
        };
        auto vec = [&](const glm::vec3 &value) {
            return "[" + number(value.x) + ", " + number(value.y) + ", " + number(value.z) + "]";
        };
        auto escaped = [](const std::string &text) {
            std::string out;
            for (char c : text) {
                if (c == '\\' || c == '"') out.push_back('\\');
                if (c == '\n') { out += "\\n"; continue; }
                out.push_back(c);
            }
            return out;
        };
        std::ostringstream out;
        out << "{\n";
        out << "  \"note\": \"" << escaped(fileNote) << "\",\n";
        out << "  \"camera\": { \"eye\": " << vec(fallback.eye)
            << ", \"target\": " << vec(fallback.target)
            << ", \"fovDeg\": " << number(fallback.fov) << " },\n";
        out << "  \"beam\": {\n";
        out << "    \"direction\": " << vec(fallback.beamDir) << ",\n";
        out << "    \"origin\": " << vec(fallback.beamOrigin) << ",\n";
        out << "    \"halfExtent\": [" << number(fallback.beamHalf.x) << ", " << number(fallback.beamHalf.y) << "],\n";
        out << "    \"rays\": " << fallback.beamRays << ",\n";
        out << "    \"marker\": { \"point\": " << vec(fallback.beamPoint)
            << ", \"normal\": " << vec(fallback.beamNormal)
            << ", \"radius\": " << number(fallback.beamRadius)
            << ", \"albedo\": " << vec(fallback.beamAlbedo) << " }\n";
        out << "  },\n";
        out << "  \"receiver\": {\n";
        out << "    \"point\": " << vec(fallback.wallPoint) << ",\n";
        out << "    \"normal\": " << vec(fallback.wallNormal) << ",\n";
        out << "    \"radius\": " << number(fallback.wallRadius) << ",\n";
        out << "    \"albedo\": " << vec(fallback.wallAlbedo) << ",\n";
        out << "    \"mapHalf\": " << number(fallback.mapHalf) << ",\n";
        out << "    \"bins\": " << fallback.bins << "\n";
        out << "  },\n";
        out << "  \"defaults\": {\n";
        out << "    \"material\": { \"type\": \"dielectric\", \"albedo\": " << vec(fallback.albedo)
            << ", \"rough\": " << number(fallback.rough) << ", \"eta\": " << number(fallback.eta) << " },\n";
        out << "    \"transform\": { \"scale\": " << vec(fallback.scale)
            << ", \"rotateDeg\": " << vec(fallback.rotate)
            << ", \"translate\": " << vec(fallback.translate) << " }\n";
        out << "  },\n";
        out << "  \"meshes\": [\n";
        for (size_t i = 0; i < catalog.size(); ++i) {
            const MeshEntry &entry = catalog[i];
            out << "    {\n";
            out << "      \"path\": \"Models/" << entry.name << "\",\n";
            out << "      \"triMax\": " << entry.triMax << ",\n";
            out << "      \"material\": { \"type\": \"dielectric\", \"albedo\": " << vec(entry.albedo)
                << ", \"rough\": " << number(entry.rough) << ", \"eta\": " << number(entry.eta) << " },\n";
            out << "      \"transform\": { \"scale\": " << vec(entry.scale)
                << ", \"rotateDeg\": " << vec(entry.rotate)
                << ", \"translate\": " << vec(entry.translate) << " }\n";
            out << "    }" << (i + 1 == catalog.size() ? "\n" : ",\n");
        }
        out << "  ]\n}\n";
        const std::filesystem::path temporary = sceneJson.string() + ".tmp";
        {
            std::ofstream file(temporary);
            if (!file) return;
            file << out.str();
        }
        std::filesystem::rename(temporary, sceneJson);
    }

    void consumeGizmoEdit() {
        bool apply = false;
        bool save = false;
        glm::vec3 translate;
        glm::vec3 rotate;
        glm::vec3 scale;
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            apply = gizmoApply;
            save = gizmoSave;
            translate = gizmoTranslate;
            rotate = gizmoRotate;
            scale = gizmoScale;
            gizmoApply = gizmoSave = false;
        }
        if (!apply && !save) return;
        if (apply) {
            meshTranslate = translate;
            meshRotate = rotate;
            meshScale = scale;
            rememberTransform();
            mountLens();
        }
        if (save) writeSceneJson();
        std::lock_guard<std::mutex> lock(inputMutex);
        note = formatTrs(meshTranslate, meshRotate, meshScale);
        if (save) note += "    已写入场景 JSON";
    }

    bool beginGizmo(const glm::vec2 &pixel) {
        GizmoFrame frame;
        {
            std::lock_guard<std::mutex> lock(imageMutex);
            frame = gizmoFrame;
        }
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            if (!editMode) return false;
        }
        GizmoPart part = GizmoPart::None;
        int axis = -1;
        if (!hitGizmo(frame, pixel, part, axis)) return false;
        const Ray ray = rayFromPixel(frame, pixel);
        float param = frame.axisLen;
        axisClosest(frame.origin, frame.axis[axis], ray, param);
        glm::vec3 hit = frame.origin;
        if (part == GizmoPart::Rotate && !planeHit(frame.origin, frame.axis[axis], ray, hit)) return false;
        if (part != GizmoPart::Rotate) planeHit(frame.origin, frame.axis[axis], ray, hit);
        std::lock_guard<std::mutex> lock(inputMutex);
        gizmoDragging = true;
        gizmoPart = part;
        gizmoAxis = axis;
        grabFrame = frame;
        grabPixel = pixel;
        grabParam = param;
        grabHit = hit;
        grabTranslate = frame.translate;
        grabRotate = frame.rotate;
        grabScale = frame.scale;
        gizmoTranslate = frame.translate;
        gizmoRotate = frame.rotate;
        gizmoScale = frame.scale;
        return true;
    }

    void dragGizmo(const glm::vec2 &pixel) {
        GizmoPart part;
        int axis;
        GizmoFrame frame;
        glm::vec3 translate;
        glm::vec3 rotate;
        glm::vec3 scale;
        float param0;
        glm::vec3 hit0;
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            if (!gizmoDragging) return;
            part = gizmoPart;
            axis = gizmoAxis;
            frame = grabFrame;
            translate = grabTranslate;
            rotate = grabRotate;
            scale = grabScale;
            param0 = grabParam;
            hit0 = grabHit;
        }
        const Ray ray = rayFromPixel(frame, pixel);
        if (part == GizmoPart::Translate) {
            float param = param0;
            if (!axisClosest(frame.origin, frame.axis[axis], ray, param)) return;
            translate = frame.origin + frame.axis[axis] * (param - param0);
        } else if (part == GizmoPart::Rotate) {
            glm::vec3 hit;
            if (!planeHit(frame.origin, frame.axis[axis], ray, hit)) return;
            glm::vec3 local(0.f);
            local[axis] = 1.f;
            const float angle = signedAngle(frame.axis[axis], hit0 - frame.origin, hit - frame.origin);
            const glm::mat4 turned = objectRotation(rotate) * glm::rotate(glm::mat4(1.f), angle, local);
            rotate = eulerFromRotation(turned);
        } else if (part == GizmoPart::Scale) {
            float param = param0;
            if (!axisClosest(frame.origin, frame.axis[axis], ray, param)) return;
            if (std::abs(param0) < 1e-4f) return;
            scale[axis] = glm::clamp(scale[axis] * (param / param0), 0.02f, 80.f);
        }
        std::lock_guard<std::mutex> lock(inputMutex);
        gizmoTranslate = translate;
        gizmoRotate = rotate;
        gizmoScale = scale;
        gizmoApply = true;
        note = formatTrs(translate, rotate, scale);
    }

    void endGizmo() {
        std::lock_guard<std::mutex> lock(inputMutex);
        if (!gizmoDragging) return;
        gizmoDragging = false;
        gizmoApply = true;
        gizmoSave = true;
    }

    void resize(int w, int h) {
        film.setResolution(w, h);
        film.clear();
        camera.zoom(0);
        spp = 0;
    }

    void clearFilm() {
        film.clear();
        spp = 0;
    }

    bool receiverBin(const glm::vec3 &point, int &bx, int &by) const {
        const glm::vec3 rel = point - wall.point;
        const float u = (glm::dot(rel, wall.x_axis) + mapHalf) / (2.f * mapHalf);
        const float v = (glm::dot(rel, wall.z_axis) + mapHalf) / (2.f * mapHalf);
        if (u < 0.f || v < 0.f || u >= 1.f || v >= 1.f) return false;
        bx = glm::clamp(static_cast<int>(u * causticBins), 0, causticBins - 1);
        by = glm::clamp(static_cast<int>(v * causticBins), 0, causticBins - 1);
        return true;
    }

    glm::vec3 causticAt(const glm::vec3 &point) const {
        if (caustic.empty()) return {};
        int x = 0, y = 0;
        if (!receiverBin(point, x, y)) return {};
        return glm::vec3(caustic[static_cast<size_t>(y * causticBins + x)]);
    }

    glm::vec3 shadeCaustic(const glm::ivec2 &pixel) const {
        auto hit = scene.intersect(camera.generateRay(pixel));
        if (!hit.has_value()) return { 0.03f, 0.032f, 0.036f };
        if (hit->material == &wallMat) {
            const glm::vec3 pattern = causticAt(hit->hit_point);
            return wallAlbedo * (0.16f + 5.f * pattern);
        }
        if (hit->material == &beamMat) return { 2.2f, 2.1f, 1.7f };
        const glm::vec3 normal = glm::normalize(hit->normal);
        const float shade = 0.22f + 0.78f * std::abs(glm::dot(normal, glm::vec3(0.f, 0.f, 1.f)));
        return { shade, shade, shade };
    }

    bool buildCaustic() {
        if (meshDirty.load()) return false;
        const int rays = beamRays;
        const glm::vec3 axisU = glm::normalize(glm::cross(
            std::abs(beamDirection.y) < 0.9f ? glm::vec3(0.f, 1.f, 0.f) : glm::vec3(1.f, 0.f, 0.f),
            beamDirection));
        const glm::vec3 axisV = glm::normalize(glm::cross(beamDirection, axisU));
        struct ExitRay { glm::vec3 origin; glm::vec3 direction; bool valid; };
        std::vector<ExitRay> exits(static_cast<size_t>(rays) * rays);
        thread_pool.parallelFor(rays, rays, [&](size_t ix, size_t iy) {
            const float u = -beamHalf.x + 2.f * beamHalf.x * (static_cast<float>(ix) + 0.5f) / rays;
            const float v = -beamHalf.y + 2.f * beamHalf.y * (static_cast<float>(iy) + 0.5f) / rays;
            Ray ray { beamOrigin + axisU * u + axisV * v, beamDirection };
            for (int bounce = 0; bounce < 6; ++bounce) {
                auto hit = scene.intersect(ray);
                if (!hit.has_value() || hit->material != &glass) {
                    if (bounce > 0) exits[iy * rays + ix] = { ray.origin, ray.direction, true };
                    return;
                }
                const glm::vec3 outward = glm::normalize(hit->normal);
                const bool front = glm::dot(ray.direction, outward) < 0.f;
                const glm::vec3 n = front ? outward : -outward;
                const float eta = front ? (1.f / ior) : ior;
                const float cosI = glm::clamp(glm::dot(-ray.direction, n), 0.f, 1.f);
                const float sin2T = eta * eta * (1.f - cosI * cosI);
                if (sin2T > 1.f) return;
                const glm::vec3 next = glm::normalize(eta * ray.direction + (eta * cosI - std::sqrt(1.f - sin2T)) * n);
                ray.origin = hit->hit_point;
                ray.direction = next;
            }
        }, false);
        thread_pool.wait();
        if (meshDirty.load()) return false;

        std::vector<int> bins(static_cast<size_t>(causticBins) * causticBins, 0);
        int hitCount = 0;
        for (const auto &exit : exits) {
            if (!exit.valid) continue;
            const float nd = glm::dot(exit.direction, wall.normal);
            if (std::abs(nd) < 1e-6f) continue;
            const float t = glm::dot(wall.point - exit.origin, wall.normal) / nd;
            if (t <= 0.f) continue;
            int bx = 0, by = 0;
            if (!receiverBin(exit.origin + t * exit.direction, bx, by)) continue;
            bins[static_cast<size_t>(by * causticBins + bx)] += 1;
            hitCount += 1;
        }
        int peak = 1;
        caustic.assign(bins.size(), 0.f);
        for (size_t i = 0; i < bins.size(); ++i) peak = std::max(peak, bins[i]);
        for (size_t i = 0; i < bins.size(); ++i) caustic[i] = static_cast<float>(bins[i]) / static_cast<float>(peak);
        causticReady = true;
        std::lock_guard<std::mutex> lock(inputMutex);
        note = "焦散命中 " + std::to_string(hitCount) + "/" + std::to_string(rays * rays);
        return true;
    }

    bool applyInput(float dt) {
        uint32_t keys = held.load();
        float tx = 0, ty = 0, z = 0;
        bool wantReset = false;
        bool wantSave = false;
        int newW = 0, newH = 0;
        ViewMode mode = ViewMode::Render;
        bool clay = false;
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            tx = turnX;
            ty = turnY;
            z = zoomDelta;
            turnX = turnY = zoomDelta = 0;
            wantReset = reset;
            wantSave = save;
            reset = save = false;
            newW = pendingW;
            newH = pendingH;
            pendingW = pendingH = 0;
            mode = view;
            clay = editMode;
        }

        bool moved = false;
        dt *= 0.8f;
        if (keys & KeyW) { camera.move(dt, Direction::Forward); moved = true; }
        if (keys & KeyS) { camera.move(dt, Direction::Backward); moved = true; }
        if (keys & KeyA) { camera.move(dt, Direction::Left); moved = true; }
        if (keys & KeyD) { camera.move(dt, Direction::Right); moved = true; }
        if (keys & KeyUp) { camera.move(dt, Direction::Up); moved = true; }
        if (keys & KeyDown) { camera.move(dt, Direction::Down); moved = true; }
        if (tx != 0 || ty != 0) {
            camera.turn({ tx, ty });
            moved = true;
        }
        if (z != 0) {
            camera.zoom(z);
            moved = true;
        }
        if (newW > 0 && newH > 0) {
            resize(newW, newH);
            moved = false;
        } else if (moved || wantReset) {
            clearFilm();
        }
        if (wantSave) {
            writePPM(film, "build/gui/lens.ppm", !clay && mode != ViewMode::Normal);
            std::lock_guard<std::mutex> lock(inputMutex);
            note = "已保存 build/gui/lens.ppm";
        }
        return !clay && mode != ViewMode::Normal;
    }

    void renderBatch() {
        using clock = std::chrono::steady_clock;
        const auto now = clock::now();
        float dt = std::chrono::duration<float>(now - lastTick).count();
        lastTick = now;
        if (dt > 0.2f) dt = 0.2f;
        consumePendingModel();
        consumeGizmoEdit();

        const int epoch = inputEpoch.load();
        const int clayEpochAtStart = clayEpoch.load();
        const bool reinhard = applyInput(dt);
        ViewMode mode;
        bool clay = false;
        int batch = 1;
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            mode = view;
            clay = editMode;
            batch = sppBatch;
        }
        if (clay) batch = 1;
        if (!clay && mode != ViewMode::Normal && !causticReady && !buildCaustic()) {
            awake.store(true);
            return;
        }

        const size_t w = film.getWidth();
        const size_t h = film.getHeight();
        const int seed = spp;
        std::atomic<bool> abandoned { false };
        thread_pool.parallelFor(w, h, [&](size_t x, size_t y) {
            if (abandoned.load(std::memory_order_relaxed) || meshDirty.load()) return;
            if (clayEpoch.load(std::memory_order_relaxed) != clayEpochAtStart) {
                abandoned.store(true, std::memory_order_relaxed);
                return;
            }
            for (int i = 0; i < batch; ++i) {
                const glm::ivec3 pixel { static_cast<int>(x), static_cast<int>(y), seed + i };
                glm::vec3 color;
                if (clay) color = shadeWhite(camera, scene, { pixel.x, pixel.y }, -beamDirection);
                else if (mode == ViewMode::Normal) color = normals.renderPixel(pixel);
                else color = shadeCaustic({ pixel.x, pixel.y });
                film.addSample(x, y, color);
            }
        });
        thread_pool.wait();
        if (abandoned.load(std::memory_order_relaxed)) {
            awake.store(true);
            return;
        }
        spp += batch;
        if (clay && held.load() == 0 && inputEpoch.load() == epoch) awake.store(false);

        std::vector<uint8_t> pixels;
        writeRGBA(film, pixels, reinhard);
        GizmoFrame frame;
        if (clay) captureGizmo(frame);

        std::string caption;
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            caption = note;
        }
        std::lock_guard<std::mutex> lock(imageMutex);
        rgba.swap(pixels);
        gizmoFrame = frame;
        shownW = static_cast<int>(film.getWidth());
        shownH = static_cast<int>(film.getHeight());
        shownSpp = spp;
        shownView = mode;
        shownClay = clay;
        shownBatch = batch;
        shownNote = caption;
    }

    std::unique_ptr<Model> lens;
    std::filesystem::path modelsDir;
    std::filesystem::path sceneJson;
    std::string fileNote;
    std::vector<std::string> modelNames;
    std::vector<MeshEntry> catalog;
    MeshEntry fallback;
    std::string currentModel;
    std::string pendingModel;
    std::atomic<bool> meshDirty { false };
    glm::vec3 meshScale { 1.f };
    glm::vec3 meshRotate { 0.f };
    glm::vec3 meshTranslate { 0.f };
    float ior = 1.55f;
    int triMax = 0;
    Plane beam;
    Plane wall;
    DielectricMaterial glass;
    DiffuseMaterial wallMat;
    DiffuseMaterial beamMat;
    Scene scene;
    Film film;
    Camera camera;
    PathTracingRenderer path;
    NormalRenderer normals;
    glm::vec3 beamDirection { 0.f, 0.f, -1.f };
    glm::vec3 beamOrigin { 0.f };
    glm::vec2 beamHalf { 0.49f };
    int beamRays = 256;
    float mapHalf = 1.4f;
    int causticBins = 256;
    glm::vec3 wallAlbedo { 0.74f };
    glm::vec3 beamMatAlbedo { 1.f, 0.97f, 0.88f };
    std::vector<float> caustic;
    bool causticReady = false;

    std::atomic<bool> running { true };
    std::atomic<bool> awake { true };
    std::atomic<int> inputEpoch { 0 };
    std::atomic<int> clayEpoch { 0 };
    std::atomic<uint32_t> held { 0 };
    std::mutex inputMutex;
    float turnX = 0, turnY = 0, zoomDelta = 0;
    bool reset = false;
    bool save = false;
    int pendingW = 0, pendingH = 0;
    int sppBatch = 1;
    bool editMode = false;
    bool gizmoDragging = false;
    bool gizmoApply = false;
    bool gizmoSave = false;
    GizmoPart gizmoPart = GizmoPart::None;
    int gizmoAxis = -1;
    GizmoFrame grabFrame;
    glm::vec2 grabPixel { 0.f };
    float grabParam = 0.f;
    glm::vec3 grabHit { 0.f };
    glm::vec3 grabTranslate { 0.f };
    glm::vec3 grabRotate { 0.f };
    glm::vec3 grabScale { 1.f };
    glm::vec3 gizmoTranslate { 0.f };
    glm::vec3 gizmoRotate { 0.f };
    glm::vec3 gizmoScale { 1.f };
    ViewMode view = ViewMode::Render;
    std::string note;
    std::string sceneNote;
    int spp = 0;
    std::chrono::steady_clock::time_point lastTick = std::chrono::steady_clock::now();

    std::mutex imageMutex;
    std::vector<uint8_t> rgba;
    GizmoFrame gizmoFrame;
    int shownW = 0, shownH = 0, shownSpp = 0, shownBatch = 1;
    ViewMode shownView = ViewMode::Render;
    bool shownClay = false;
    std::string shownNote;
};


std::filesystem::path findModelsDir(const std::filesystem::path &scenePath) {
    const std::filesystem::path candidates[] = {
        "Models",
        "CPUPathTracing/Models",
        scenePath.parent_path().parent_path().parent_path() / "Models",
        // CPUPathTracing 与 lixiongguo.github.io 平级时的站点模型目录
        "../lixiongguo.github.io/assets/Models",
        "../lixiongguo.github.io/CPUPathTracing/Models",
    };
    for (const auto &path : candidates) {
        if (std::filesystem::is_directory(path)) return path;
    }
    return {};
}

std::vector<std::string> listObjModels(const std::filesystem::path &directory) {
    std::vector<std::string> names;
    if (directory.empty()) return names;
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".obj") continue;
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::filesystem::path findSceneJson() {
    const std::filesystem::path candidates[] = {
        "renderer/Scenes/caustics-lens.json",
        "CPUPathTracing/renderer/Scenes/caustics-lens.json",
        "../CPUPathTracing/renderer/Scenes/caustics-lens.json",
    };
    for (const auto &path : candidates) {
        if (std::filesystem::exists(path)) return path;
    }
    return {};
}

std::filesystem::path resolveMesh(const std::filesystem::path &scenePath, const std::filesystem::path &meshPath) {
    if (meshPath.is_absolute() && std::filesystem::exists(meshPath)) return meshPath;
    if (std::filesystem::exists(meshPath)) return meshPath;
    const std::filesystem::path beside = scenePath.parent_path() / meshPath;
    if (std::filesystem::exists(beside)) return beside;
    const std::filesystem::path fromProject = scenePath.parent_path().parent_path().parent_path() / meshPath;
    if (std::filesystem::exists(fromProject)) return fromProject;
    return {};
}

void readCamera(const Json &camera, MeshEntry &entry) {
    entry.eye = camera.vec3("eye");
    entry.target = camera.vec3("target");
    entry.fov = camera.number("fovDeg");
}

void readBeam(const Json &beam, MeshEntry &entry) {
    entry.beamDir = beam.vec3("direction");
    entry.beamOrigin = beam.vec3("origin");
    const Json &half = beam.need("halfExtent");
    if (half.arr.size() != 2) throw std::runtime_error("beam.halfExtent 需要 2 个数");
    entry.beamHalf = { static_cast<float>(half.arr[0].num), static_cast<float>(half.arr[1].num) };
    entry.beamRays = beam.integerOr("rays", entry.beamRays);
    const Json &marker = beam.need("marker");
    entry.beamPoint = marker.vec3("point");
    entry.beamNormal = marker.vec3("normal");
    entry.beamRadius = marker.number("radius");
    entry.beamAlbedo = marker.vec3Or("albedo", entry.beamAlbedo);
}

void readReceiver(const Json &receiver, MeshEntry &entry) {
    entry.wallPoint = receiver.vec3("point");
    entry.wallNormal = receiver.vec3("normal");
    entry.wallRadius = receiver.number("radius");
    entry.wallAlbedo = receiver.vec3Or("albedo", entry.wallAlbedo);
    entry.mapHalf = receiver.numberOr("mapHalf", entry.mapHalf);
    entry.bins = receiver.integerOr("bins", entry.bins);
}

void readMeshBody(const Json &mesh, MeshEntry &entry, const std::filesystem::path &scenePath) {
    if (const Json *meshPath = mesh.find("path")) {
        entry.path = resolveMesh(scenePath, meshPath->str);
        if (entry.path.empty()) throw std::runtime_error("找不到网格 " + meshPath->str);
        entry.name = entry.path.filename().string();
    }
    entry.triMax = mesh.integerOr("triMax", entry.triMax);
    if (const Json *material = mesh.find("material")) {
        entry.eta = material->numberOr("eta", entry.eta);
        entry.rough = material->numberOr("rough", entry.rough);
        entry.albedo = material->vec3Or("albedo", entry.albedo);
    }
    if (const Json *transform = mesh.find("transform")) {
        entry.scale = transform->vec3Or("scale", entry.scale);
        entry.rotate = transform->vec3Or("rotateDeg", entry.rotate);
        entry.translate = transform->vec3Or("translate", entry.translate);
    }
    if (const Json *camera = mesh.find("camera")) readCamera(*camera, entry);
    if (const Json *beam = mesh.find("beam")) readBeam(*beam, entry);
    if (const Json *receiver = mesh.find("receiver")) readReceiver(*receiver, entry);
    if (const Json *note = mesh.find("note")) entry.note = note->str;
}

void fillDesc(const MeshEntry &entry, SceneDesc &desc) {
    desc.note = entry.note;
    desc.eye = entry.eye;
    desc.target = entry.target;
    desc.fov = entry.fov;
    desc.meshPath = entry.path;
    desc.triMax = entry.triMax;
    desc.meshScale = entry.scale;
    desc.meshRotate = entry.rotate;
    desc.meshTranslate = entry.translate;
    desc.eta = entry.eta;
    desc.rough = entry.rough;
    desc.glassAlbedo = entry.albedo;
    desc.beamDir = entry.beamDir;
    desc.beamOrigin = entry.beamOrigin;
    desc.beamHalf = entry.beamHalf;
    desc.beamRays = entry.beamRays;
    desc.beamPoint = entry.beamPoint;
    desc.beamNormal = entry.beamNormal;
    desc.beamRadius = entry.beamRadius;
    desc.beamAlbedo = entry.beamAlbedo;
    desc.wallPoint = entry.wallPoint;
    desc.wallNormal = entry.wallNormal;
    desc.wallRadius = entry.wallRadius;
    desc.wallAlbedo = entry.wallAlbedo;
    desc.mapHalf = entry.mapHalf;
    desc.bins = entry.bins;
}

SceneDesc loadSceneDesc(const std::filesystem::path &path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("打不开场景 " + path.string());
    std::stringstream buffer;
    buffer << in.rdbuf();
    const Json root = JsonParser(buffer.str()).parse();
    MeshEntry shared;
    readCamera(root.need("camera"), shared);
    readBeam(root.need("beam"), shared);
    readReceiver(root.need("receiver"), shared);
    if (glm::dot(shared.beamDir, shared.beamDir) < 1e-8f) throw std::runtime_error("beam.direction 不能是零向量");
    if (const Json *note = root.find("note")) shared.note = note->str;

    MeshEntry fallback = shared;
    if (const Json *defaults = root.find("defaults")) readMeshBody(*defaults, fallback, path);
    fallback.note = "这个模型还没写进场景 JSON，用的是 defaults。要单独调整，在 meshes 里加一项。";

    const Json &meshes = root.need("meshes");
    if (meshes.arr.empty()) throw std::runtime_error("场景 JSON 没有网格");
    SceneDesc desc;
    for (const Json &mesh : meshes.arr) {
        MeshEntry entry = shared;
        entry.scale = fallback.scale;
        entry.rotate = fallback.rotate;
        entry.translate = fallback.translate;
        entry.eta = fallback.eta;
        entry.rough = fallback.rough;
        entry.albedo = fallback.albedo;
        entry.triMax = fallback.triMax;
        readMeshBody(mesh, entry, path);
        if (entry.path.empty()) throw std::runtime_error("meshes 项缺少 path");
        desc.catalog.push_back(std::move(entry));
    }
    desc.fallback = std::move(fallback);
    fillDesc(desc.catalog.front(), desc);
    return desc;
}

} // namespace
