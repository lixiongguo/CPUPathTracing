# MIS 代码分析与 PBRT 对照

> 本文梳理本仓库中 MIS（Multiple Importance Sampling，多重重要性采样）的实现位置、数学原理、与 PBRT 的章节对应关系，以及和原书实现的差异与可留意问题。

## 1. MIS 要解决什么问题

直接光照积分是三个因子的乘积：

\[
L_d=\int_{\Omega} \underbrace{L_i(\omega_i)}_{\text{入射光}}\;\underbrace{f_r(\omega_o,\omega_i)}_{\text{BSDF}}\;\underbrace{|\cos\theta_i|}_{\text{几何}}\;d\omega_i
\]

可以分别针对 \(L_i\) 和 \(f_r\cdot|\cos\theta|\) 设计重要性采样分布，但很难直接对**乘积**采样。于是有两种策略，各自只在特定情形下有效：

| 只用一种策略 | 什么时候炸 | 原因 |
|---|---|---|
| 只采样光源（贴合 \(L_i\)，`sampleLight`） | 近镜面/低粗糙度金属、粗糙面配大光源 | 采出的方向几乎都落在 BRDF 波瓣之外，绝大多数样本贡献为 0；偶尔命中时由于 \(p_l\) 很小，\(f_rL_i/p_l\) 形成巨大尖峰 |
| 只采样 BSDF（贴合 \(f_r\cos\theta\)，`sampleBSDF`） | 小面积光源、环境贴图里极亮的太阳 | 随机方向几乎打不中光源，绝大多数样本为 0；偶尔打中则除以极小的 BSDF PDF，出现「萤火虫」噪点 |

而「一半样本采光源、一半采 BSDF 再平均」同样无效：方差可加，一旦某个估计量混入尖峰，与另一个低方差估计量相加并不会消掉它（PBRT 4ed §2.2.3）。

MIS 的做法是**两种策略都采样，但按「该方向上谁更擅长采样」分配权重**（β=2 幂启发式）：

\[
w_l=\frac{p_l^2}{p_l^2+p_b^2},\qquad w_b=\frac{p_b^2}{p_b^2+p_l^2}
\]

\[
L_d=\frac{w_l\,f_rL_i|\cos\theta|}{p_l}+\frac{w_b\,f_rL_i|\cos\theta|}{p_b}
\]

当某个样本由「不擅长的策略」以很小的 \(p\) 采到，而「擅长的策略」在该点 PDF 很大时，分母里的对方 PDF 会把尖峰压下去。\(w_l+w_b=1\) 时是无偏的凸组合，两个分支不会重复计入同一份贡献。直观地说，MIS 让「小光源」和「镜面高光」这两类原本互斥的优势自动互补，无需按场景手动切换策略。

代价是：每个采样器都必须能**评估对方策略在任意方向上的 PDF**（不只是返回自己生成样本时的 PDF），这正是 `Light` 和 `Material` 接口成对提供 `sampleLight`/`getPDF`、`sampleBSDF`/`PDF` 的原因。

## 2. 代码清单

| 层次 | 文件 | 在 MIS 中的角色 |
|---|---|---|
| 权重函数 | `src/renderer/path_tracing_renderer.cpp:5` | `PowerHeuristic`（β=2 幂启发式） |
| 权重三处调用 | `src/renderer/path_tracing_renderer.cpp:25-33`、`:54-69`、`:86-104` | BSDF 路径命中面光源 / NEE 直接光 / 路径逃逸到无限远光源 |
| 开关 | `include/renderer/base_renderer.hpp:6-15` | `use_mis` 由 `DEFINE_RENDERER` 宏注入所有 Renderer |
| 双光源采样器 | `include/shape/scene.hpp:18-31`、`:44-52` | `light_sampler` 与 `light_sampler_compensated` 并存 |
| 选择光源 | `src/light/light_sampler.cpp:3-22`、`include/light/light_sampler.hpp:24-30` | 按 Φ 建 AliasTable，`getProb()` 给出选灯 PMF |
| 光源 PDF 接口 | `include/light/light.hpp:7-22` | `sampleLight(..., allow_mis_compensation)` / `getPDF(...)` |
| 面积光 PDF | `src/light/area_light.cpp:8-25`、`:38-49` | 面积测度 → 立体角测度的雅可比 |
| 均匀无限光补偿 | `src/light/uniform_infinite_light.cpp:8-30` | MIS 开启时完全不采样、PDF=0 |
| 环境贴图补偿 | `src/light/image_infinite_light.cpp:4-28`、`:30-52`、`:62-76` | 双 AliasTable：原始分布 + 减均值补偿分布 |
| BSDF PDF 接口 | `include/material/material.hpp:7-22` | `PDF()`、`isDeltaDistribution()` |
| 对比实验 | `src/mis_compare.cpp:71-98`、`src/main.cpp:80-98`、`build.sh:145-195` | 渲染 `mis_on.ppm` / `mis_off.ppm` 并校验两图不同 |

## 3. 核心代码与分析

### 3.1 权重函数

```cpp
// src/renderer/path_tracing_renderer.cpp:5-7
float PowerHeuristic(float pdf_j, float pdf_k) {
    return pdf_j * pdf_j / (pdf_j * pdf_j + pdf_k * pdf_k);
}
```

即 Veach 幂启发式 \(w_j=\frac{(n_jp_j)^\beta}{(n_jp_j)^\beta+(n_kp_k)^\beta}\)，此处 \(n_j=n_k=1\)（每种策略各取 1 个样本）、β=2 硬编码，与 PBRT 的 `PowerHeuristic(1, fPdf, 1, gPdf)` 完全一致。传入的两个 PDF 必须同测度（立体角）、同概率口径：都是「选灯概率 × 该灯方向 PDF」或「BSDF 方向 PDF」。

### 3.2 三处 MIS 加权

**(1) BSDF 路径命中面积光源**（`src/renderer/path_tracing_renderer.cpp:25-33`）：

```cpp
if (hit_info->material && hit_info->material->area_light) {
    float weight_bsdf = 1;
    if (!last_is_specular && use_mis) {
        float light_source_prob = light_sampler.getProb(hit_info->material->area_light);
        float light_pdf = hit_info->material->area_light->getPDF(ray.origin, hit_info->hit_point, hit_info->normal, allow_mis_compensation);
        weight_bsdf = PowerHeuristic(last_bsdf_pdf, light_source_prob * light_pdf);
    }
    L += weight_bsdf * beta * hit_info->material->area_light->getRadiance(ray.origin, hit_info->hit_point, hit_info->normal);
}
```

`beta` 在上一次 BSDF 采样时已乘过 `f·|cos|/p_b`（`:77`），所以这里只需乘 \(w_b=PowerHeuristic(p_b,p_l)\)。`last_is_specular` 为真时跳过加权（delta BSDF 无法被光源采样命中，故 \(w_b=1\)），对应 PBRT 的 `sampledSpecular` 判断。

**(2) NEE 光源采样**（`src/renderer/path_tracing_renderer.cpp:54-69`）：

```cpp
last_is_specular = hit_info->material->isDeltaDistribution();
if (!last_is_specular && use_mis) {
    auto light_source_sample = light_sampler.sample(rng.uniform());
    if (light_source_sample.has_value()) {
        auto light_sample = light_source_sample->light->sampleLight(hit_info->hit_point, scene.getRadius(), rng, allow_mis_compensation);
        if (light_sample.has_value() && (!scene.intersect({ hit_info->hit_point, light_sample->light_point - hit_info->hit_point }, 1e-5, 1.f - 1e-5))) {
            glm::vec3 light_direction_local = frame.localFromWorld(light_sample->light_direction);
            float bsdf_pdf = hit_info->material->PDF(hit_info->hit_point, light_direction_local, view_direction);
            float weight_light = use_mis
                ? PowerHeuristic(light_sample->pdf * light_source_sample->prob, bsdf_pdf)
                : 1.f;
            L += weight_light * beta * hit_info->material->BSDF(hit_info->hit_point, light_direction_local, view_direction)
                * glm::abs(light_direction_local.y) * light_sample->Le / (light_sample->pdf * light_source_sample->prob);
        }
    }
}
```

这里 \(p_l=\text{light\_sample->pdf}\times\text{prob}\)，\(p_b=\text{bsdf\_pdf}\)，`weight_light = PowerHeuristic(p_l, p_b)`，与 (1) 对偶。

**(3) 路径逃逸到无限远光源**（`src/renderer/path_tracing_renderer.cpp:86-104`）：

```cpp
} else {
    for (const auto *infinite_light : scene.getInfiniteLights()) {
        float weight_bsdf = 1.f;
        if (use_mis) {
            float light_source_prob = light_sampler.getProb(infinite_light);
            float light_pdf = infinite_light->getPDF(ray.origin, light_point, -light_direction, allow_mis_compensation);
            weight_bsdf = PowerHeuristic(last_bsdf_pdf, light_source_prob * light_pdf);
        }
        L += weight_bsdf * beta * infinite_light->getRadiance(ray.origin, light_point, -light_direction);
    }
}
```

与 (1) 同构，只是光源位于无穷远（`light_point = origin + 2R·d`），对每个无限光源单独算 \(p_l\)。

### 3.3 支撑 MIS 的 PDF 基础设施

- **选灯 PMF**：`LightSampler::build`（`src/light/light_sampler.cpp:3-14`）按 `Phi(scene_radius)` 建 `AliasTable`，`getProb()` 返回 Φ 归一化概率；`AliasTable::sample` 是 O(1) Walker alias（`src/sample/alias_table.cpp:45-53`）。因此 `light_source_sample->prob` 即 \(p_{\text{choose}}\)，与 `sampleLight` 返回的方向 PDF 相乘构成 \(p_l\)。
- **面积 → 立体角换元**：`src/light/area_light.cpp:22-24`、`:46-48`，
  \[
  \det J=\frac{|\cos\theta_L|}{r^2},\qquad p_\omega=\frac{p_A}{\det J}=p_A\frac{r^2}{|\cos\theta_L|}
  \]
  保证与 `DiffuseMaterial::PDF` 的余弦 PDF 同测度。
- **环境贴图 PDF**：`src/light/image_infinite_light.cpp:50` / `:75`，`gird_prob·W·H / (2π²·sinθ·w·h)`，即 50×50 网格单元概率除以对应立体角 \(d\omega=2π²\sinθ/(WH)\)（等距柱状投影）。
- **MIS 补偿（关键）**：`allow_mis_compensation = use_mis`（`path_tracing_renderer.cpp:19`）承担的是 PBRT 中 `allowIncompletePDF` 的职责，同时驱动三件事：
  1. `scene.getLightSampler(true)` 选 `light_sampler_compensated`（`include/shape/scene.hpp:25-31,52`），把 `impossible()==true` 的 `UniformInfiniteLight` 从选灯表中剔除；
  2. `UniformInfiniteLight::sampleLight` / `getPDF` 在补偿开启时直接返回空 / 0（`src/light/uniform_infinite_light.cpp:9-11,26-28`）：均匀环境光是常数，BSDF 采样已足够，再让光源采样参与反而徒增方差；
  3. `ImageInfiniteLight` 构造两套 alias table（`src/light/image_infinite_light.cpp:17-27`）：第二套把每个 50×50 网格的通量减去网格均值并截断到 0，只对环境亮区采样，暗区 PDF 置 0、留给 BSDF 采样覆盖。这是 PBRT 4ed §2.2.3「MIS Compensation」与 §12.5.2 补偿分布的直接实现。

- **Delta 特判**：`isDeltaDistribution()`（`include/material/specular_material.hpp:11`、`src/material/microfacet_theory.cpp:65-67` 以 `alpha<=1e-3` 判 delta）控制 `last_is_specular`，三个 MIS 分支都在 delta 上退化为 \(w=1\)。

### 3.4 对比实验

`src/mis_compare.cpp:74-98` 搭建「地面 + 漫反射球 + 镜面球 + 小球面光源」场景，分别以 `setUseMis(true/false)` 渲染 480×360×64spp 输出 `mis_on.ppm` / `mis_off.ppm`；`build.sh test` 检查两图不同。仓库中这两张图确有显著差异（518400 字节像素中 484006 字节不同，最大通道差 254），说明 64spp 下 MIS+NEE 与纯路径追踪的收敛速度/噪声差别很大。

## 4. 与 PBRT 的章节对应

| 本仓库 | PBRT 第 4 版（2023） | PBRT 第 3 版（2018） |
|---|---|---|
| `PowerHeuristic` | §2.2.3 *Improving Efficiency*，式 (2.15)，β=2 硬编码（对照 `BalanceHeuristic` 式 (2.14)） | §13.10.1 *Multiple Importance Sampling*（Ch.13 Monte Carlo Integration） |
| `renderPixel` 三处权重与主循环 | **§13.4 *A Better Path Tracer***，`PathIntegrator::Li` 与式 (13.10)：\(p_l=p\cdot p_{\mathrm{Li}}\)、BSDF 命中面光/无限光 \(w_b=PowerHeuristic(1,p_b,1,p_l)\)、`specularBounce` 时 \(w=1\) | §14.3.1 *Estimating the Direct Lighting Integral*，`EstimateDirect`；§14.5 *Path Tracing* |
| 按 Φ 选灯 + AliasTable | §12.2 *Light Samplers* | §14.2 *Sampling Light Sources* |
| `AreaLight` 的 `det_J` | §12.3 *Area Lights* / §3.6 分布换元 | §14.2 面积光源采样与 PDF 转换 |
| `allow_mis_compensation`、双 LightSampler、`UniformInfiniteLight` 不采样 | **§2.2.3 "MIS Compensation"** + **§12.5.1 *Uniform Infinite Lights*** 的 `allowIncompletePDF` | §13.10.1 MIS 理论（补偿分布思想源自 Veach 1997） |
| `ImageInfiniteLight` 减均值补偿分布 | **§12.5.2 *Image Infinite Lights***：`compensatedDistribution` 减去平均像素权重后截断为 0；书中报告 MSE 再降约 1.52 倍 | §12.5 *Infinite Area Lights* |
| `q` / `eta_scale` 的 Russian Roulette | §13.4 `rrBeta = beta * etaScale` | §13.7.1 *Russian Roulette and Splitting* |

一句话定位：**理论在 4ed §2.2.3（MIS/补偿），工程在 4ed §13.4（PathIntegrator）+ §12.5（无限光源 MIS 补偿）；对应 3ed 为 §13.10.1 + §14.3.1 + §14.5。**

## 5. 与 PBRT 的差异与可留意问题

1. **开关语义不同**：`setUseMis(false)` 同时关掉了 NEE 和 MIS 权重（`path_tracing_renderer.cpp:55`），所以 `mis_on/mis_off` 对比的是「MIS+NEE vs 纯 PT」，而非「有 MIS 的直接光 vs 无权重 NEE」。后者的实现在 `src/renderer/simple_path_tracing_renderer.cpp:36-47`（调 `scene.getLightSampler(false)`、无权重）。
2. **`allow_mis_compensation` 命名混淆**：它实际承担 PBRT 的 `allowIncompletePDF` 职责，并与 `use_mis` 共用同一个布尔量。
3. **`PowerHeuristic` 缺 0/0 防护**：两个 PDF 同时为 0 时 `0/0` 产生 NaN；PBRT 中通常在 `p_l == 0` 时提前返回。
4. **`ImageInfiniteLight` 构造循环疑似笔误**：`src/light/image_infinite_light.cpp:9` 内层循环写 `y < image->getWidth()` 而非 `getHeight()`，非正方形 HDRI 会出错或越界。
5. **`eta_scale` 未参与 MIS**：仅用于 Russian Roulette（`path_tracing_renderer.cpp:35-37`），跨折射界面时 BSDF 侧 PDF 未做 PBRT 的 \(\eta^2\) 一致性修正；另 `view_direction.y == 0` 的 `continue`（`:49-52`）未重置 `last_bsdf_pdf` / `last_is_specular`，理论上可能把上一弹状态带入下一交点。

## 6. 复现对比

在具备 `cpp/deps` 依赖的 macOS/Linux 环境下：

```bash
./build.sh test   # 80x60 spp=4 冒烟渲染，并校验 mis_on.ppm 与 mis_off.ppm 不同
./build.sh run    # 480x360 spp=64，输出到 build/out/
```
