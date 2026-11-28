# 滤波器系数缓存与输出采样率切换的作用范围分析报告

对象代码：FluidSynth 2.6.3（分支 `task/187`）
涉及文件：

- `src/rvoice/fluid_iir_filter_impl.cpp` — 系数计算、sin/cos 预计算表、滤波器主循环
- `src/rvoice/fluid_iir_filter.c` / `.h` — 滤波器状态、`set_fres`/`set_q`、平滑斜坡
- `src/rvoice/fluid_rvoice.c` — 每缓冲区调用 `fluid_iir_filter_calc()`、`fluid_rvoice_set_output_rate`
- `src/synth/fluid_synth.c` — `fluid_synth_set_sample_rate_LOCAL()`、`fluid_synth_set_sample_rate_immediately()`、sincos 表初始化
- `src/synth/fluid_voice.c` — `fluid_voice_set_output_rate()`、`fluid_voice_off()`、音高/包络的速率相关预计算

---

## 1. 系数有效条件：截止频率、共振与采样率共同决定什么

### 1.1 系数的完整依赖链

滤波器是 RBJ Cookbook 双二阶（Direct-II），传递函数

```
        b0 + b1·z⁻¹ + b2·z⁻²
H(z) = ----------------------   （系数已归一化到 a0，b0==b2 记为 b02）
        1  + a1·z⁻¹ + a2·z⁻²
```

系数由且仅由两个无量纲量决定（`fluid_iir_filter_calculate_coefficients()`，`fluid_iir_filter_impl.cpp:56`）：

- **归一化角频率** `ω = 2π · f_c / F_s`（f_c 为截止频率 Hz，F_s 为输出采样率），通过 `sin ω`、`cos ω` 进入公式；
- **线性 Q**（由 `fluid_iir_filter_q_from_dB()` 把 SoundFont 的 centibel 转成线性值，clip 到 [0, 96] dB 后减 3.01 dB 再取 `10^(q_dB/20)`，`fluid_iir_filter.c:62`），通过 `α = sin ω / (2Q)` 进入公式；SF2 滤波器额外乘增益 `1/√Q`（SF2.01 p.59 的共振峰补偿）。

具体地（低通）：

```
a0_inv = 1/(1+α)   a1 = -2·cosω·a0_inv   a2 = (1-α)·a0_inv
b02 = (1-cosω)·a0_inv·gain/2             b1 = (1-cosω)·a0_inv·gain
```

**结论一：系数的有效条件是三元组 `(f_c, Q, F_s)` 不变。** f_c 或 Q 变化、或 F_s 变化（ω 随之变化），旧系数即失效。注意 f_c 与 F_s 只以比值 `f_c/F_s` 出现——这是判断"缓存是否仍代表当前声音处理"的核心。

### 1.2 sin/cos 查找表把 F_s 固化在合成器创建时刻

为避免实时计算 sin/cos，实现把 ω 按 1 音分步长预计算成表（`fluid_iir_filter_init_table()`，`fluid_iir_filter_impl.cpp:41`）：

```
tab[i] = ( sin ω_i , cos ω_i )，  ω_i = 2π · ct2hz(1500 + i) / F_s_table
         i ∈ [0, 12000]，覆盖 1500..13500 音分（约 8.18 Hz..20 kHz，经 fluid_ct2hz 的上下限裁剪）
```

其中 `ct2hz(c) = 440 · 2^((c-6900)/1200)`（`fluid_conv.c:51`，逆函数 `fluid_hz2ct` 见 `fluid_conv.c:314`）。

**关键事实：该表只在 `new_fluid_synth()` 中构建一次（`fluid_synth.c:1194`），`fluid_synth_set_sample_rate_LOCAL()`（`fluid_synth.c:3817`）不重建它。** 因此 `F_s_table` 恒等于 synth 创建时的 `synth.sample-rate`，与后续任何速率切换脱钩。这是本报告第 4 节"可保证范围"边界的主要来源。

### 1.3 缓存复用的判据（代码实际执行的检查）

声部内缓存的系数 `(b02, b1, a1, a2)` 在两级被复用：

**(a) 缓冲区之间。** 每个 64 采样缓冲区（`FLUID_BUFSIZE=64`）开始处，`fluid_rvoice_write()` 调用 `fluid_iir_filter_calc()`（`fluid_rvoice.c:432,440`）。仅当下列之一成立才重算系数（`calc_coeff_flag`，`fluid_iir_filter_impl.cpp:342`）：

- `filter_startup`（首次或 Q 从 < `Q_MIN=0.001` 恢复）；
- `|fres − last_fres| > 1 音分`（显著跳变，同时启动线性平滑斜坡）；
- 小变化但 `last_fres != fres`（直接设置，不平滑，见 issue #1679 的修复注释）。

Q 的变化不在此处检查——由 `set_q()` 启动的 `q_incr_count` 斜坡在 apply 阶段自然触发逐样本重算（`fluid_iir_filter.c:116-132`）。

**(b) 缓冲区内部（逐样本斜坡中）。** `fluid_iir_filter_apply_local()`（`fluid_iir_filter_impl.cpp:295`）只有在

```
q_incr_count <= 0  &&  fres_incr_count > 1  &&  |fres_incr| < 1 音分/样本
```

三个条件同时满足时才选择 `REUSE_COEFFICIENTS=true` 的模板实例；循环内用 `table_index != previous_table_index`（`fluid_iir_filter_impl.cpp:260-265`）决定是否重算。即：

> **可复算的复用判据**：缓存系数有效 ⟺
> ① `sincos_index(last_fres)` 自上次计算以来未变（f_c 漂移未跨过 1 音分表项边界）；
> ② `last_q` 自上次计算以来未变（Q 斜坡已结束，`q_incr_count==0`）；
> ③ `F_s_table == F_s_当前输出`（sin/cos 表仍对应当前输出速率）。
>
> 代码对 ① 用 `previous_table_index` 显式跟踪，对 ② 用 `apply_local` 的入口条件保证（Q 在斜坡中则退化为逐样本重算）；**对 ③ 没有任何跟踪**——表没有速率标签，声部滤波器状态里也没有速率代际计数。

①的量化误差界：f_c 落在同一表项内时，ω 的相对误差不超过 `2^(1/1200) − 1 ≈ 5.78×10⁻⁴`，即复用引入的截止频率偏差 < 1 音分（人耳不可辨）；这也是 `CENTS_STEP=1` 的设计依据。

### 1.4 平滑斜坡的速率语义

- Q 变化：固定 64 样本（`FLUID_BUFSIZE`）线性插值（`fluid_iir_filter.c:123`）。
- f_c 显著变化：`64 × clip(last_q, 1, 5)` 样本线性插值——Q 越高相位越陡，平滑越慢以防爆音（`fluid_iir_filter_impl.cpp:392-410`）。
- 音量：`amp_incr` 按 64 样本斜坡（`fluid_rvoice.c:98`）。

斜坡长度以**样本数**计，不以秒计：切换采样率不改变斜坡的正确性（系数轨迹不变），只改变其墙钟时长。

### 1.5 音频历史状态的角色

`hist1/hist2` 是 Direct-II 延迟线（`fluid_iir_filter_impl.cpp:207-210`），承载滤波器的连续音频状态。它**从不因参数变化而重置**——系数切换（无论阶跃还是斜坡）都复用同一段历史，这正是平滑过渡无爆音的前提；它只在 `fluid_iir_filter_reset()`（note-on/声部重置）清零，以及幅值低于 1e-20 时做反 denormal 清零（`fluid_iir_filter_impl.cpp:275-282`）。hist 本身不含速率信息：同样的 hist 在新旧系数下都"合法"，但物理含义（它所代表的模拟状态）随 `f_c/F_s` 改变而漂移——这属于切换瞬间无法避免的瞬态，不在任何缓存判据的负责范围内。

---

## 2. 采样率变化如何传达到已有声部

### 2.1 入口

- 公开 API `fluid_synth_set_sample_rate()` **自 2.4.4 起是空操作**，只记录错误日志（`fluid_synth.c:3858-3862`）。官方推荐路径是销毁 synth 与音频驱动后以新 `synth.sample-rate` 重建（见该函数文档注释）。
- 唯一生效的内部路径是 `fluid_synth_set_sample_rate_immediately()`（`fluid_synth.c:3867`），仅供 JACK 驱动在 jackd 速率不匹配时调用（`fluid_jack.c:488`），且要求调用时无渲染在进行。

### 2.2 传播链

```
fluid_synth_set_sample_rate_immediately
 ├─ fluid_synth_set_sample_rate_LOCAL            (fluid_synth.c:3817)
 │   ├─ clip 到 [8000, 96000] Hz，更新 synth->sample_rate
 │   ├─ 重算 min_note_length_ticks
 │   └─ 对每个声部 fluid_voice_set_output_rate   (fluid_voice.c:380)
 │       ├─ 若声部正在发声 → fluid_voice_off()   → rvoice 事件 fluid_rvoice_voiceoff：
 │       │     音量/调制包络被强制置为 FLUID_VOICE_ENVFINISHED
 │       │     (fluid_rvoice.c:929-935)，下一次 fluid_rvoice_write 在
 │       │     fluid_rvoice.c:320 返回 0，声部从混音器移除 —— 硬切断，无淡出
 │       ├─ 更新 voice->output_rate
 │       └─ 向 rvoice 与 overflow_rvoice 各推送异步事件 fluid_rvoice_set_output_rate，
 │            该事件只重算 max_filter_fres_ct = hz2ct(0.45·F_s_new)  (fluid_rvoice.c:756-762)
 └─ fluid_rvoice_mixer_set_samplerate            (fluid_rvoice_mixer.cpp:778)
     ├─ chorus:  fluid_chorus_samplerate_change（LFO/延迟线重建）
     ├─ reverb:  fluid_revmodel_samplerate_change（可能因内存分配失败而降级）
     ├─ limiter: fluid_limiter_samplerate_change
     └─ ladspa:  fluid_ladspa_set_sample_rate
```

### 2.3 没有传达到的部分

速率切换**不会**更新以下速率相关状态：

| 状态 | 在哪里固化旧速率 | 后果 |
|---|---|---|
| sin/cos 系数表 | 仅 `new_fluid_synth` 构建（`fluid_synth.c:1194`） | 切换后**所有**新老声部的系数都对应 `ω = 2πf/F_s_old`，见第 3 节 |
| `root_pitch_hz` | note-on / `GEN_OVERRIDEROOTKEY` 时按 `ct2hz(root)·output_rate/sample_rate` 计算（`fluid_voice.c:844`） | 幸存声部（见下）音高按 `F_s_new/F_s_old` 偏移 |
| 包络/LFO 的缓冲区计数 | `fluid_voice_update_volenv` 等在 note-on/Gen 变更时按 `output_rate` 折算（`fluid_voice.c:1049-1051`） | 对被杀掉的声部无意义；新声部用新速率计算，正确 |
| 滤波器缓存系数、`last_fres/last_q`、斜坡计数 | 声部被强制 finished，不再渲染 | 无（除 overflow 尾音外） |

### 2.4 三者分工小结

- **系数复用**（`previous_table_index`、`calc_coeff_flag`）负责：在 `(f_c 表项, Q)` 均未变化时跳过重算，保证稳态渲染零额外开销；其正确性依赖"表与输出速率一致"这一未被检查的前提。
- **平滑过渡**（`fres_incr/q_incr` 逐样本斜坡、`amp_incr`、Q 自适应的斜坡长度）负责：参数变化在 64~320 样本内连续完成，避免相位突变引起的爆音。它只在**单个声部生命周期内、单一采样率下**工作。
- **音频历史状态**（`hist1/hist2`）负责：跨参数变化保持滤波器延迟线连续，使过渡本身不产生不连续；它不为"切换后响应是否等于目标响应"提供任何保证。

---

## 3. 当前实现可保证的范围

### 3.1 能保证的

1. **切换瞬间不存在"带着旧系数继续发声"的主声部。** 所有正在发声的声部在 `fluid_voice_set_output_rate` 中被 `fluid_voice_off` 强制结束（包络 → FINISHED，下一缓冲区移除）。也就是说，当前实现回答"仍在发声的乐器如何保持正确滤波响应"的方式是：**不让它们继续发声**。`fluid_synth_set_sample_rate` 的文档注释也明言切换"总是产生可闻的咔哒声"。
2. **抗混叠上限正确跟随新速率。** `max_filter_fres_ct = hz2ct(0.45·F_s_new)` 通过 rvoice 事件更新，截止频率的**音分裁剪边界**在新速率下正确。
3. **切换后新建的声部**，其包络时长、LFO 速率、音高（`root_pitch_hz`）均按新速率计算——这些维度是正确的。
4. **单一声部生命周期内**（速率恒定），第 1.3 节的复用判据 ①② 由代码严格保证，缓存始终代表当前 `(f_c, Q)` 的声音处理，复用误差 < 1 音分。

### 3.2 不能保证的（实际行为与偏差量）

1. **sin/cos 表不重建 → 切换后所有滤波器的实际截止频率按比例偏移。** 表项 i 固化了 `ω_i = 2π·f_i/F_s_old`。在新速率 F_s_new 下，用该系数实现的滤波器，其实际 −3 dB 点为

   ```
   f_real = ω_i · F_s_new / 2π = f_i · (F_s_new / F_s_old)
   ```

   **可复算判据**：对任意目标截止 f_c（音分 c），切换后实际截止为
   `f_real = 440 · 2^((c−6900)/1200) · F_s_new/F_s_old`（在 1500..13500 音分裁剪域内）。
   例：44100 → 22050 Hz，所有滤波器截止频率**翻倍**（+1200 音分，高八度）；48000 → 44100 Hz，截止 ×0.91875（约 −152 音分）。Q 值（无量纲）不受影响，但 `α = sinω/2Q` 中的 sinω 错配会使实际共振峰高度/位置一并偏移。此偏差影响切换后**新触发**的声部，不只是切换时在发声的声部。
2. **overflow_rvoice 的释放尾音会带着旧状态穿越切换。** `fluid_voice_off` 只作用于 `voice->rvoice`（`UPDATE_RVOICE0`，`fluid_voice.c:1437-1440`）；重触发场景下存放旧声部释放尾音的 `overflow_rvoice` 不被终止，它将以旧速率算出的 `root_pitch_hz`（音高偏移 `F_s_new/F_s_old`）、旧缓存系数、旧表继续渲染，直到包络自然结束（上限为释放段时间）。其 `max_filter_fres_ct` 会被事件更新，与旧系数形成短暂的不一致组合。
3. **效果链的切换是有损的。** 混响/合唱按新速率重建（文档明言产生爆音，且内存分配可能静默失败导致混响质量下降），其内部延迟线历史不保留。
4. **切换事件是异步的。** rvoice 事件经事件队列在渲染线程分发；API 返回到事件生效之间，渲染仍按旧参数进行（JACK 路径要求在渲染外调用，部分缓解）。

### 3.3 验证方法（可复算）

- 系数复算：给定 `c`（音分）与 `q_dB`，按 `f = 440·2^((c−6900)/1200)`、`ω = 2πf/F_s`、`α = sinω/(2·10^((q_dB/10−3.01)/20))` 与 1.1 节公式可独立算出全部四个系数，与 `fluid_iir_filter_t` 中缓存值比对（注意实现用单精度 `IIR_COEFF_T=float`）。
- 表一致性：对任意表项 i，检查 `sincos_table[i].sin ≈ sin(2π·ct2hz(1500+i)/F_s_当前)`；不成立即说明表速率滞后——这正是当前实现切换后的状态。
- 响应判据：切换后滤波器对频率 f 的响应等于"未切换时、截止频率设为 `f_c·F_s_old/F_s_new`"的响应；等效地，实测 −3 dB 点应落在 `f_c·F_s_new/F_s_old ± 1 音分` 内。

---

## 4. 接入方接受采样率切换结果所需的条件

若以**官方支持的方式**使用（公开 API 已废弃、为空操作）：不存在运行中切换；接入方必须销毁音频驱动与 synth，修改 `synth.sample-rate` 设置后重建。此时全部状态（sincos 表、声部、效果链）都在新速率下一致初始化，第 1 节的系数有效条件自然满足——这是唯一能保证"切换后滤波响应正确"的现成路径。

若接入方选择使用（或底层驱动触发）`fluid_synth_set_sample_rate_immediately` 的 JACK 路径，则必须接受：

1. **所有发声中的声部被硬切断**（无淡出，可能有爆音）；仅 overflow 释放尾音残留，且其音高与滤波响应短暂失真（≤ 释放尾长）。
2. **混响/合唱/限制器重建**带来的可闻咔哒声，以及混响内存分配失败时无法获知的质量降级。
3. **滤波器截止频率整体偏移 `F_s_new/F_s_old` 倍**（当前代码的实际行为，因 sincos 表不重建），直到下次重建 synth 才恢复。接入方若依赖准确的滤波响应（如依赖 GEN_FILTERFC 的音色塑形），**不能**把该路径切换后的输出视为满足 SF2 语义的输出。
4. 切换前后 `synth.sample-rate` 设置值与实际输出速率的一致性由接入方自行维护（JACK 回调场景下由驱动对齐）。

若接入方需要"运行中切换且滤波响应连续正确"，当前实现不满足，需要的改动方向（超出本报告范围，仅列判据）是：在 `fluid_synth_set_sample_rate_LOCAL` 中同步重建 sincos 表（或给表加速率代际标签并使 1.3 节判据③可检查）、重算每个 rvoice 的 `root_pitch_hz` 与包络/LFO 计数、对所有存活滤波器置 `filter_startup` 以强制按新表重算系数——并自行处理 hist 历史在两种速率语义下的瞬态。

---

## 附：关键符号与常量

| 名称 | 值 / 定义 | 位置 |
|---|---|---|
| `FLUID_BUFSIZE` | 64 样本 | `fluidsynth_priv.h:121` |
| `CENTS_STEP` / `FRES_MIN` / `FRES_MAX` | 1 / 1500 / 13500 音分 | `fluid_iir_filter.h:86-94` |
| `Q_MIN` | 0.001（线性） | `fluid_iir_filter.h:33` |
| 截止频率下限 | `hz2ct(5 Hz)`；上限 `hz2ct(0.45·F_s)` | `fluid_iir_filter_impl.cpp:368,355` |
| f_c 平滑长度 | `64 × clip(Q,1,5)` 样本 | `fluid_iir_filter_impl.cpp:394-400` |
| Q 平滑长度 | 64 样本 | `fluid_iir_filter.c:123` |
| 速率合法范围 | [8000, 96000] Hz | `fluid_synth.c:3820` |
