# 音序器速度比例（time scale）变更契约报告

对象代码：本仓库 FluidSynth（分支 `task/179`，对应 2.6.x 代码线）
涉及文件：

- `src/midi/fluid_seq.c` — 音序器主体（刻度换算、scale 变更、`fluid_sequencer_process()`）
- `src/midi/fluid_seq_queue.cpp` — 按时间戳排序的事件堆与分派循环
- `src/midi/fluid_seqbind.c` — synth 客户端绑定（sample timer、MIDI 事件回调）
- `src/synth/fluid_event.h` / `src/synth/fluid_event.c` — 事件结构（`time` 字段）与 `FLUID_SEQ_SCALE` 事件
- `include/fluidsynth/seq.h`、`include/fluidsynth/event.h` — 公开 API 契约注释
- `src/synth/fluid_synth.c` — sample timer 与音频块渲染（`fluid_synth_render_blocks`）
- `test/test_seq_scale.c` — 唯一的 scale 变更回归测试

本报告区分三类时间：

| 记号 | 含义 | 可见位置 |
|---|---|---|
| **E**：事件携带时间 | 事件入队时盖在 `fluid_event_t.time` 上的**绝对 tick**（无符号 32 位） | 回调参数 `event`，`fluid_event_get_time()` |
| **D**：分派回调观察时间 | 回调首参 `time`，即分派发生时音序器的当前 tick | 回调首参；等于分派瞬间的 `fluid_sequencer_get_tick()` |
| **S**：音频实际发声时间 | 目标 synth 客户端在回调里调用 `fluid_synth_noteon()` 后，音符进入渲染管线对应的音频采样位置 | 库内不暴露；只能由 sample timer 与块渲染顺序推断 |

所有公式均可用本仓库源码复算，文中标注的探针实测数据来自独立验证程序（见附录 A），不改变库行为。

---

## 1. 速度比例变更前后，事件刻度与实际送达时间的关系

### 1.1 两个时间域与分段线性刻度函数

音序器内部同时维护两个域（`fluid_seq.c:42-69`）：

- **墙钟毫秒域 `m`**：手动模式下来自调用方传入 `fluid_sequencer_process(seq, msec)` 的单调毫秒；注册了 synth 客户端时，由 `fluid_seqbind_timer_callback()`（`fluid_seqbind.c:170-175`）按 synth 已渲染采样数换算给出（`fluid_synth.c:589`，`msec = 1000 * (ticks - starttick) / sample_rate`）。系统计时器模式（已废弃）下来自 `fluid_curtime()`。
- **tick 域 `T(m)`**：对外的"音序时间"，单位由 scale 决定。

scale 的定义是 **ticks/秒**，默认 1000（1 tick = 1 ms）。tick 不是连续累计量，而是以**最近一次 scale 变更点为原点的分段线性函数**。核心换算在 `fluid_sequencer_get_tick_LOCAL()`（`fluid_seq.c:525-538`）：

```
T(m) = start_ticks + floor( (m - startMs) * scale / 1000 )          ……(式 1)
```

其中三个状态量：

- `startMs`：最近一次 scale 变更时的墙钟毫秒；
- `start_ticks`：该时刻冻结的 tick 值（`fluid_seq.c:583-585`）；
- `scale`：当前 ticks/秒。

`fluid_sequencer_set_time_scale()`（`fluid_seq.c:566-586`）的全部动作就是：

```
scale       = 新值;
startMs     = currentMs;      // 最近一次 process() 写入的墙钟时间
start_ticks = cur_ticks;      // 最近一次 process() 算出的 tick
```

**关键点：scale 变更只重设分段原点，不触碰事件队列。** 队列里已排队事件的 `time` 字段（E）不会被改写（`fluid_seq_queue.cpp` 中没有任何对 scale 的引用，全文件仅按 `time` 排序/出队）。头文件注释所说"已调度事件会相应调整"（`fluid_seq.c:559-560`），实现上指的是**tick→墙钟的映射换了斜率，而不是事件被重新盖戳**。

### 1.2 绝对时刻与相对延时各自的基准

入队路径 `fluid_sequencer_send_at()`（`fluid_seq.c:475-499`）：

```
now = fluid_sequencer_get_tick(seq);          // 入队瞬间的当前 tick
if (!absolute) time = now + time;             // 相对 → 绝对
fluid_event_set_time(evt, time);              // 事件永远以绝对 tick 盖戳
```

由此得到两条基准规则：

1. **绝对时刻（`absolute=TRUE`）**：E 就是调用方给定的 tick 值，基准是**音序器创建以来的绝对 tick 轴**。该 tick 轴在 scale 变更处连续（见 1.3），但 tick 与未来墙钟的换算斜率从此刻起改变。
2. **相对延时（`absolute=FALSE`）**：相对值在**入队那一刻**就被折叠成绝对 tick `now + delta`，基准是**入队瞬间的当前 tick 状态**（调用时的 scale 与原点）。入队之后再改 scale，不会追溯调整这个已盖戳的 E；但该 E 对应的墙钟送达时间会随新斜率变化。相对语义只在"入队瞬间"成立一次，队列中不存在"相对事件"这种持久对象。

### 1.3 scale 变更前后的可复算关系

设变更发生在墙钟 `m*`，变更前状态 `(startMs_0, start_ticks_0, s0)`，变更后 `(startMs_1=m*, start_ticks_1=T(m*), s1)`。

**tick 轴连续性**（式 1 在变更点两侧取值相同，因为 `start_ticks_1` 正是旧映射在 `m*` 的值）：

```
T_0(m*) = start_ticks_0 + floor((m* - startMs_0) * s0 / 1000) = start_ticks_1 = T_1(m*)
```

即**当前 tick 在 scale 变更瞬间不跳变**（前提见第 2 节：变更必须发生在两次 `process()` 之间且 `cur_ticks` 已反映 `m*`）。

**已排队事件 E 的墙钟送达时间**：事件在满足 `T(m) >= E` 的第一次 `process()` 中出队（`fluid_seq_queue.cpp:234`，`top.time <= cur_ticks`）。取浮点反解（忽略 floor 量化）：

- 变更前已会送达（`E <= start_ticks_1`）：不受影响；
- 变更后才送达（`E > start_ticks_1`）：

```
m_送达(E) ≈ m* + (E - start_ticks_1) * 1000 / s1                ……(式 2)
```

即**事件保持其 tick 不变，剩余 tick 距离按新 scale 重新折算墙钟**。定义速度比 `r = s1 / s0`，则变更点之后、同一剩余 tick 距离对应的墙钟时长变为原来的 `1/r`：scale 减半（r=0.5）则后续演奏放慢一倍，scale 加倍则加快一倍。

**新投递事件**：在变更后的任意墙钟 `m ≥ m*` 入队，其 tick 基准为 `T_1(m)`；无论绝对还是相对，E 都落在新分段上，送达时间统一由式 2 支配。因此"已排队"与"随后投递"的事件**共享同一条 tick 轴和同一个新斜率**，在 tick 语义上是同一套解释。

### 1.4 整数量化与 32 位回绕（可复算的边界）

- 式 1 经 `double` 计算后截断为 `unsigned int`（`fluid_seq.c:536-537`），每个 process 周期最多产生近 1 tick 的截断误差；scale 越大、单步毫秒越大，误差越明显。
- `T(m)`、E、D 均为 `unsigned int`，tick 轴在约 `2^32` tick 处自然回绕；队列比较是无符号比较（`fluid_seq_queue.cpp:47`，`ltime < rtime`），回绕后短时间内的先后次序仍成立，但跨越回绕点调度超长事件无保护。
- `set_time_scale()` 拒绝 NaN 与 `scale <= 0`（`fluid_seq.c:571-581`），其余任意正值都接受，包括会让单毫秒 tick 增量远大于 1 的大 scale。

### 1.5 实测核对（附录 A 探针，手动 1ms 步进泵入）

| 场景 | 操作 | 事件 E | 实测 dispatch 墙钟 | 式 2 预测 |
|---|---|---|---|---|
| A | ms500 在回调外把 1000→500 | 1000 | **1500 ms** | 500 + (1000−500)·1000/500 = 1500 ✓ |
| B | tick500 回调内把 1000→500 | 1000 | **1500 ms** | 同上 ✓ |
| D | ms700 在回调外把 1000→2000 | 800 | **750 ms**（见 2.3） | 700 + (800−700)·1000/2000 = 750 ✓ |
| E | tick500 回调内把 1000→2000 | 800 | **650 ms** | 500 + (800−500)·1000/2000 = 650 ✓ |

A/B 与 D/E 分别同数：**在 tick 算术层面，回调内与回调外改 scale 给出完全相同的刻度关系**。二者的差异不在公式，而在第 2 节的调用时序安全性。

---

## 2. 回调内继续投递 vs. 回调外调整比例：同一播放时间解释是否成立

### 2.1 分派机制：回调内投递为何安全

`fluid_sequencer_process()`（`fluid_seq.c:614-622`）每个墙钟步只做三件事：更新 `currentMs` → 算 `cur_ticks` → 在持锁状态下运行队列分派。分派循环（`fluid_seq_queue.cpp:226-251`）对每个到期事件**先弹出堆、再调用 `fluid_sequencer_send_now()` 同步执行客户端回调**。因此：

- 回调内调用 `fluid_sequencer_send_at()` 投递的新事件进入已经空出堆顶的队列，堆结构不会被并发破坏（注释明确说明这一设计，`fluid_seq_queue.cpp:241-243`）；
- 回调内调用 `set_time_scale()` 时，`cur_ticks` 与 `currentMs` 就是本次分派的一致状态，`start_ticks = cur_ticks`、`startMs = currentMs` 严格配对；
- 回调内新投递、且 E ≤ 当前 `cur_ticks` 的事件，会在**同一次 process 调用的 while 循环内继续出队**（出队后重新检查堆顶），即"连同批分派"。

`test_seq_scale.c` 的标准模式正是：timer 回调 → 先 `set_time_scale()` → 再用绝对 tick 0/120/…/480 投递一批音符 → 再预约 720 tick 后的下一次 timer 回调。回归测试断言的 41 个回调时间（`test_seq_scale.c:39-47`）全部与式 1/式 2 手算一致，且测试中 `time == fluid_event_get_time(event)` 逐事件相等（D == E），证明**回调内路径下，事件携带时间与分派观察时间在 1ms 步进时完全吻合**。

### 2.2 回调外调整：算术成立，但 API 明确不支持

`set_time_scale()` 的公开契约（`fluid_seq.c:562-564`）原文：

> May only be called from a sequencer callback or initially when no event dispatching happens. Otherwise it will mess up your event timing, because you have zero control over which events are affected by the scale change.

原因不是刻度公式（公式在任何调用点都成立），而是**调用点与分派点之间没有同步关系**：

1. **与分派的竞态**：注册 synth 客户端后，`fluid_sequencer_process()` 由 synth 渲染线程经 sample timer 驱动（`fluid_seqbind.c:134-135, 170-175`）。用户线程在两个音频块之间调用 `set_time_scale()` 时，无法判断当前队列里哪些事件已在上一块中分派、哪些留给下一块——即注释所说"无法控制哪些事件受影响"。`set_time_scale()` 自身不获取 `seq->mutex`（对比 `send_at`/`process` 均持锁，`fluid_seq.c:494-496, 619-621`），它与分派循环对 `scale/startMs/start_ticks` 的访问没有互斥保护。
2. **原点配对依赖调用时机**：函数快照的是"最近一次 process 的 `currentMs/cur_ticks`"。回调外调用时，这对状态可能滞后于真实墙钟任意时长；滞后期间 tick 轴停在旧值，变更原点并不落在调用瞬间，式 2 中的 `m*` 实际是上一个 process 时刻而非调用时刻。
3. **回调外投递同理**：`send_at()` 本身线程安全（持锁），但它读到的 `now = get_tick()` 是旧原点下的值；若与别处的 scale 变更并发，"相对延时"折叠成的绝对 tick 对应哪条分段，调用方无从判断。

### 2.3 回调外特有的失效模式：追溯性立即分派

探针场景 D（本报告 1.5）实测到回调外上调 scale 的具体危害：ms700 把 scale 1000→2000，排队事件 E=800。变更瞬间 `start_ticks=700`，下一次 process（ms701）按新斜率算出 `T=702`，……到 **ms750 时 T=800，事件立即到期分派**。该事件按旧斜率本应在 ms800 才发声，结果**提前 50ms 触发**；若 scale 上调幅度更大，使新映射在第一次 process 就满足 `cur_ticks >= E`，事件会在 scale 变更后的第一次 process 中被**追溯式成批放出**（同一 process 的 while 循环把所有"突然到期"的事件一次性排空），造成伴奏节奏的突发聚集。回调内变更不会产生意外，因为调用方在同一个回调里明确知道 `cur_ticks` 并据此安排 E。

另外，手动泵入模式（`use_system_timer=FALSE` 且不注册 synth）下，如果调用方自己保证只在两次 `process()` 之间单线程调用，回调外变更的数值结果与回调内相同（探针 A 与 B 同值即为证据）——但这只是调用方自行构造了等效于"无分派期间"的初始条件，不改变 API 契约。

### 2.4 回调观察时间 D 与事件时间 E 的系统性偏差

即使完全遵守回调内规则，D 也不保证等于 E。`seq.h:48-54` 的回调契约明确：`time` 可能比事件 tick 晚几个 tick。机制是分派只在 process 边界检查 `top.time <= cur_ticks`：

- 手动 1ms 步进、scale=1000 时，每步 tick 增量为 1，D 与 E 实测相等（探针 B/C、`test_seq_scale`）；
- 泵入粒度为 100ms 时（探针 C），E=1000 的事件在 `m=1000` 的 process 中分派，D=1000 仍相等；但只要事件 tick 不落在 process 采样点上（典型为非 1000 的 scale，如 s=320 时每 ms 仅 0.32 tick），`cur_ticks` 会跳过 E，D 成为 ≥ E 的第一个 process tick，偏差为一个泵入步长内的 tick 数；
- synth 驱动模式下，process 的步长由音频块决定：sample timer 在每个 64 采样块（`FLUID_BUFSIZE=64`，`fluidsynth_priv.h:121`）渲染前触发，44.1kHz 下约每 1.45ms 一次，D 的粒度即为该块周期折算的 tick 数。

因此**回调内用相对 tick 链式投递会累积漂移**（每跳一次回调，`now` 取的是偏晚的 D 而非 E）；`seq.h:51-54` 与 `fluid_seq.c:473` 均要求此类用法改用绝对 tick。`test_seq_scale.c` 全程使用绝对时间，正是该规则的示范。

### 2.5 调用方安排伴奏事件的适用条件

综合以上，"同一播放时间解释"成立需要同时满足：

1. **scale 变更只在两处发起**：① 音序器客户端回调内（推荐，含 `FLUID_SEQ_SCALE` 事件——它在 synth 客户端回调里被转成 `set_time_scale()`，`fluid_seqbind.c:327-329`，天然满足回调内约束）；② 尚无任何分派发生的初始化阶段。不要从用户/其他线程直接调用。
2. **伴奏事件统一用绝对 tick 调度**（`absolute=TRUE`），以音乐时间轴（节拍/小节换算出的 tick）为基准；避免在回调链中用相对 tick 反复续投，防止 D 相对 E 的逐跳漂移。相对 tick 仅适合"一次性、紧贴当前回调"的短时延。
3. **以 E 而非 D 作为音乐时间真值**：回调里需要知道"本事件本该在何时演奏"时读 `fluid_event_get_time(event)`；D 只用于判断当前分派位置。
4. **scale 变更与事件投递在同一个回调内成组完成**，并确保新投递事件的 E ≥ 当前 `cur_ticks`，避免同批立即分派改变预期节拍点；若需要在变更点稍后发声，用 `cur_ticks + delta` 显式给出。
5. **多线程下只通过队列通信**：其他线程要改速度，就投递一个 `FLUID_SEQ_SCALE` 事件（带绝对 tick 盖戳）到目标客户端，由分派线程在回调内生效，而不是直接调 `set_time_scale()`。
6. **工程余量**：tick 为 32 位无符号值，避免跨越回绕点的长调度；scale 取正值且避免极端大值导致单步跨越多 tick 而降低时间分辨率。

---

## 3. 三类时间的保证与证据缺口

### 3.1 已有保证（源码 + 测试可证）

1. **E 是入队即固化的绝对 tick**：相对值在 `send_at()` 内一次性折叠（`fluid_seq.c:486-492`），入队后 scale 变更不改写任何队列事件（`fluid_seq_queue.cpp` 全文无 scale 引用）。
2. **tick 轴在 scale 变更点连续**：`start_ticks` 取变更前映射的当前值（`fluid_seq.c:583-585`），式 1 两侧同值；探针 A/B/D/E 实测变更瞬间 tick 无跳变。
3. **已排队与新投递事件共享同一 tick 解释**：二者都经同一入队盖戳路径、同一分派条件 `top.time <= cur_ticks`、同一式 2 墙钟反解；`test_seq_scale.c` 在每个 phase 内混合"先改 scale 再投递"，41 个期望时间全部通过（本机实测 `rc=0`）。
4. **回调内投递/变更的结构安全**：先弹堆后回调的顺序保证回调内 push 不破坏堆（`fluid_seq_queue.cpp:239-244`）；同进程持锁可重入（`fluid_rec_mutex`）。
5. **同 tick 事件的分派次序确定**：NoteOff > SystemReset > Unregistering > … > NoteOn/NOTE 的优先级比较器（`fluid_seq_queue.cpp:42-115`），有独立测试 `test_seq_evt_order`、`test_seq_event_queue_sort` 覆盖。
6. **D 的语义有公开说明**：回调 `time` 可能晚于事件 tick，文档要求绝对 tick 调度（`seq.h:48-54`）。

### 3.2 证据缺口（库未保证或未被测试覆盖的部分）

1. **S（实际发声时间）无任何直接度量**。库内没有把事件 tick 或分派时刻传递到渲染层：synth 客户端在回调中直接调 `fluid_synth_noteon()`（`fluid_seqbind.c:187-189`），音符经 rvoice 事件队列在下一个渲染块生效。可推断的链条仅为：sample timer 在块渲染**前**触发（`fluid_synth.c:5177-5180`，先 `fluid_sample_timer_process()` 后 `fluid_synth_add_ticks()` 再渲染），故回调中注入的 noteon 最早在**当前块**发声，最坏情况（回调在块边界之后才注入）延后一块——64 采样、44.1kHz 下约 1.45ms，外加音频驱动缓冲延迟。**仓库中没有测试验证 E→S 的端到端延迟**，`test_seq_scale.c` 用假 synth 回调只核对 D/E，不渲染音频；`SOUND` 宏分支仅供人工听感。
2. **回调外 `set_time_scale()` 无测试且无锁**。`test_seq_scale.c` 的全部 scale 变更都在回调内；探针场景 D 的提前/追溯分派只是手动泵入下的复现，真实音频线程并发下的竞态窗口（2.2 节第 1 点）没有任何回归测试，数据竞争本身也未被 ThreadSanitizer 类测试覆盖（`test_threading` 不涉及 scale）。
3. **D 与 E 的偏差界未量化**。文档只定性说"a few ticks too late"，没有给出关于泵入周期、scale、块大小的误差上界公式或断言；现有测试在 1ms 步进下 D==E，掩盖了粗粒度泵入（synth 驱动的真实条件）下的偏差。
4. **scale 变更对在响音符（voice 生命周期）的影响无契约**。scale 只作用于音序器 tick；已经发声的 voice 不会被变速影响，而 `FLUID_SEQ_NOTE` 在回调中拆成 noteon + 相对时长 noteoff（`fluid_seqbind.c:202-239`），noteoff 入队后若 scale 再变，其实际时长按式 2 伸缩——这一"已发声音符的收尾时间会被后续变速改变"的行为没有测试断言。
5. **32 位 tick 回绕与极端 scale 无测试**：式 1 的 unsigned 截断、回绕后的堆比较、`scale` 极大时单 process 跨多 tick 的行为均无覆盖。
6. **系统计时器模式的 scale 行为事实上未测**：该模式已废弃（`fluid_seq.c:91, 107`），但其 `fluid_curtime()` 原点路径（`fluid_seq.c:534`）与手动模式不同，无任何 scale 测试启用它。

### 3.3 结论

- **刻度层面**：速度比例变更的契约是清晰且可复算的——事件以绝对 tick 固化（E），scale 变更只平移 tick 函数的分段原点并更换斜率，tick 轴在变更点连续；已排队事件与随后投递事件遵循同一条 tick 轴，墙钟送达时间由式 2 统一支配。绝对时刻以音序器绝对 tick 轴为基准，相对延时仅在入队瞬间以当前 tick 为基准、随即固化。
- **调用约束层面**：回调内继续投递与回调外调整在**算术上等价**（探针 A/B、D/E 同值），但只有回调内（或初始化阶段）的调整满足 API 的时序契约；回调外调整面临无锁竞态、原点滞后与追溯性成批分派（2.3 实测提前 50ms 的案例）。调用方应在回调内成组完成"变速 + 绝对 tick 投递"，跨线程变速走 `FLUID_SEQ_SCALE` 事件。
- **可观测性层面**：E 与 D 的保证有源码和测试支撑；S 只能从块渲染顺序推断出"当前块至下一块"的粗粒度区间，端到端发声时刻不存在可复算的硬保证，是本契约最大的证据缺口。

---

## 附录 A：验证程序与复现方法

探针源码位于仓库外独立目录（未修改库源码）：

- `/srv/fb2/feng0732/tasks/179/probe-seq/probe_scale.c` — 初版三场景
- `/srv/fb2/feng0732/tasks/179/probe-seq/probe4.c` — 墙钟毫秒实测（本报告 1.5/2.3 数据来源）

编译方式（链接构建目录中既有的对象文件，59 个 `.o`）：

```bash
cd build-fb2-baseline
cc -I$PWD/include -I../include -I../src -I$PWD -O2 \
   -c /srv/fb2/feng0732/tasks/179/probe-seq/probe4.c -o /tmp/probe4.o
c++ /tmp/probe4.o $(find src/CMakeFiles/libfluidsynth-OBJ.dir -name '*.o' | sort) \
   -o /tmp/probe4 -lm -lgomp -lpthread -lsndfile
/tmp/probe4
```

既有回归测试：

```bash
cd build-fb2-baseline && ./test/test_seq_scale   # 实测 rc=0，41 个回调时间断言全部通过
```

## 附录 B：关键源码索引

| 主题 | 位置 |
|---|---|
| 音序器状态字段（startMs/currentMs/start_ticks/cur_ticks/scale） | `src/midi/fluid_seq.c:42-69` |
| tick 换算式 1 | `src/midi/fluid_seq.c:525-538` |
| scale 变更（原点重设、不改队列）与调用约束注释 | `src/midi/fluid_seq.c:552-586` |
| 相对→绝对折叠与事件盖戳 | `src/midi/fluid_seq.c:475-499` |
| process 与分派持锁边界 | `src/midi/fluid_seq.c:613-622` |
| 堆分派条件与"先弹后回调" | `src/midi/fluid_seq_queue.cpp:226-251` |
| 同 tick 次序比较器 | `src/midi/fluid_seq_queue.cpp:42-115` |
| 回调时间 D 的偏差契约 | `include/fluidsynth/seq.h:40-57` |
| synth sample timer 驱动 process | `src/midi/fluid_seqbind.c:131-135, 169-175` |
| noteon 即时注入 / NOTE 拆 noteoff | `src/midi/fluid_seqbind.c:187-189, 202-239` |
| SCALE 事件转 set_time_scale | `src/midi/fluid_seqbind.c:327-329` |
| 块渲染前 sample timer 顺序 | `src/synth/fluid_synth.c:5177-5191` |
| 块大小 64 采样 | `src/utils/fluidsynth_priv.h:121` |
| scale 回归测试 | `test/test_seq_scale.c` |
