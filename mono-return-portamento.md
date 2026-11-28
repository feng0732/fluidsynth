# 单音乐器连奏回选前音与滑奏起点：FluidSynth 实际行为分析

代码基线：本仓库（分支 task/175，最新提交 5500b60 "Update Changelog for 2.6.3"）。
核心文件：`src/synth/fluid_synth_monopoly.c`、`src/synth/fluid_chan.c`、`src/synth/fluid_voice.c`、`src/rvoice/fluid_rvoice.c`、`src/sfloader/fluid_defsfont.c`。

本文分析的场景（"回选前音"）：单音演奏中，按住 n1 不松、再按 n2（连奏到 n2），随后**松开 n2 而 n1 仍按住**——声音如何回到 n1 并继续。这正是 `fluid_synth_monopoly.c:58-60` 注释所述的 noteOff 连奏检测（快速颤音/trill 的支持路径）。

---

## 1. 演奏事件 → 状态演变：当前发声键、声部延续与包络处理

### 1.1 按键状态侧：monolist 连奏检测器（纯事件记录，不触碰声部）

每个 MIDI 通道有一个"连奏检测器"（`fluid_synth_monopoly.c:25-89`），由三部分组成：

- **monolist**：容量 10 的环形链表（`FLUID_CHANNEL_SIZE_MONOLIST`，`fluid_chan.h:39`），按按下顺序记录 `{note, vel}`，`i_first`/`i_last` 框定有效区间。
- **prev_note**：最近一次"前一个音"，noteOn 入列前 / noteOff 出列前更新（`fluid_chan.c:482`、`fluid_chan.c:597`）。
- **FLUID_CHANNEL_LEGATO_PLAYING**：列表非空即置位（`fluid_chan.c:438-450`），表示"还有键按着"。

事件序列 `n1_On, n2_On, n2_Off（n1 仍按住）` 的列表演变：

| 事件 | 动作 | 结果 |
|---|---|---|
| n1_On | `fluid_channel_add_monolist`（`fluid_synth_monopoly.c:331`） | 列表=[n1]，LEGATO_PLAYING 置位前 n_notes=0 → 判定**断奏**，走 `fluid_synth_noteon_mono_staccato` |
| n2_On | 入列，prev_note=n1 | 列表=[n1,n2]，n_notes>0 → 判定**连奏**，走 `fluid_synth_noteon_monopoly_legato(synth, chan, fromkey=n1, tokey=n2, vel2)`（`fluid_synth_monopoly.c:339-347`） |
| n2_Off | `search_monolist` 找到 n2 且它是 i_last；`remove_monolist` 将其移除并返回 i_prev（n1 的下标）（`fluid_chan.c:593-600`） | 列表=[n1]，仍非空 → LEGATO_PLAYING 保持，触发**回选**：`fluid_synth_noteon_monopoly_legato(synth, chan, fromkey=n2, tokey=n1, vel=monolist[i_prev].vel)`（`fluid_synth_monopoly.c:412-424`） |

回选路径的三个关键事实（`fluid_synth_monopoly.c:392-453`）：

1. **只有松开"最后按下的音"才触发回选**。若松开的不是 i_last（如按住 n1,n2,n3 时松开 n1），`remove_monolist` 返回 `i_prev = FLUID_FAILED`（`fluid_chan.c:620`），`fluid_synth_noteoff_mono_LOCAL` 直接返回 FLUID_OK——只更新列表，不动任何声部。
2. **回选使用的力度是被回选音（n1）当初 noteOn 时存入列表的力度**（`monolist[i_prev].vel`），不是刚松开音的力度。
3. 回选要求 `channel->preset != NULL` 且仍处于 LEGATO_PLAYING；若列表已空（最后一个键松开），走 `fluid_synth_noteoff_monopoly`，对发声声部执行常规 noteoff（受延音/持续音踏板约束），并把被踏板保持的音记入 `key_mono_sustained`（`fluid_synth_monopoly.c:539-597`）。

### 1.2 发声状态侧：当前发声键由 `voice->key` 的迁移决定

声部与按键之间**没有持久绑定**；关联只靠"声部的 `key` 字段等于某音高"这一可变的瞬时事实：

- 连奏模式 1（multi_retrigger，**默认**，`fluid_chan.c:89`）：`fluid_voice_update_multi_retrigger_attack` 直接改写 `voice->key = tokey; voice->vel = vel`（`fluid_voice.c:1296-1297`）。同一个声部对象在 n1→n2→(回选)n1 全程复用，"当前发声键"随每次连奏事件迁移。
- 回选时查找声部的依据是 `fluid_voice_is_on(voice) && chan 匹配 && fluid_voice_get_key(voice) == fromkey`（`fluid_synth_monopoly.c:662-670`），其中 `fluid_voice_is_on` 要求 `status == FLUID_VOICE_ON && !has_noteoff`（`fluid_voice.c:1619-1622`）——即**只接管尚未收到 noteoff 的声部**。由于 n2 的发声声部此刻 key 正是 n2（fromkey），它会被找到并接管。

### 1.3 声部延续与 SoundFont 分区的关系

`fluid_synth_noteon_monopoly_legato`（`fluid_synth_monopoly.c:650-720`）对每个候选声部做分区判定：

```c
zone_range = voice->zone_range;
if(zone_range && fluid_zone_inside_range(zone_range, tokey, vel)) { /* 延续 */ }
else { fluid_voice_release(voice); }  /* tokey 越界：强制释放 */
```

- **tokey 落在当前声部的乐器分区范围内**（key/vel 双维检查，`fluid_defsfont.c:2063-2076`）→ 声部延续。模式 1 下该分区的 `zone_range->ignore = TRUE` 被置位（`fluid_synth_monopoly.c:699`），随后 `fluid_preset_noteon` 在 `fluid_defpreset_noteon` 中经 `fluid_zone_inside_range` 跳过该乐器分区（`fluid_defsfont.c:933-937`），避免重复触发；`ignore` 是一次性的，读取后即复位（`fluid_defsfont.c:2067-2070`）。
- **tokey 越出当前分区** → 旧声部 `fluid_voice_release`（强制进入释放段，**无视延音踏板**，`fluid_voice.c:1325-1336`），同时 `fluid_preset_noteon` 为覆盖 tokey 的**新**乐器/预设分区分配新声部（`fluid_synth_monopoly.c:717-719`）。此时"回选"不是同一声部的回归，而是旧声部释放尾音 + 新声部重新起音的叠加。
- 注意一个不对称：连奏延续检查用**原始 tokey**，而 `fluid_defpreset_noteon` 的分区检查用经通道调音换算的 `tuned_key`（`fluid_defsfont.c:903-910`）。使用非默认 tuning 时，两侧对"是否在分区内"的判定可能不一致（证据见 4.2 节限制）。

### 1.4 包络处理

回选本身不产生 noteoff（被回选音 n1 从未松开），包络走向完全由连奏模式决定：

**模式 1 multi_retrigger（默认）**——`fluid_rvoice_multi_retrigger_attack`（`fluid_rvoice.c:679-729`）：
- 音量包络：若处于 DECAY/SUSTAIN/RELEASE（对数域），先把当前值换算成等效线性幅度（`fluid_cb2amp`），再跳回 ATTACK 段；`fluid_rvoice_local_retrigger_attack`（`fluid_rvoice.c:643-673`）进一步按新旧衰减量之比 `prev_peak/peak` 缩放包络当前值，并按当前值相对 1.0 的高低选择**正向或负向**attack 斜率——保证响度无跳变地过渡到新音的峰值。
- 调制包络：同样做凸曲线（convex）逆变换后跳回 ATTACK（`fluid_rvoice.c:709-728`）。
- 同时更新力度相关生成器（`GEN_ATTENUATION` 等）、键跟踪的 HOLD/DECAY、音高生成器（`fluid_voice.c:1298-1311`）。
- 听感上：是一次**带幅度连续性校正的重起音（retrigger）**，不是包络不动只滑音高。

**模式 0 retrigger**：旧声部 `fluid_voice_release` 正常释放（`fluid_synth_monopoly.c:680`），新声部由 `fluid_preset_noteon` 全新起音——两个包络独立，听感为"旧音释尾 + 新音起音"。

对照：真正的 noteoff（`fluid_rvoice_noteoff_LOCAL`，`fluid_rvoice.c:583-633`）也做类似的等效幅度换算（attack 中途被打断时把线性 attack 值换算到对数释放域），并遵守 `min_note_length` 延迟——但这只发生在列表排空或分区越界时，回选路径不经过它。

### 1.5 责任边界：按键状态 vs 实际发声状态

| 关注点 | 负责方 | 机制 |
|---|---|---|
| 哪些键还按着、按下顺序、回选目标及力度 | monolist 检测器（`fluid_chan.c`） | 纯 `{note, vel}` 环形链表；不持有声部指针 |
| 哪个声部在发声、发什么音高 | 声部池 + `voice->key` | 连奏时由 `fluid_synth_monopoly_legato` 按 (channel, key) 匹配并改写 `voice->key` |
| 声部是否可延续 | SoundFont 分区（`zone_range`） | `fluid_zone_inside_range` 判定；越界即释放并补新声部 |
| 踏板保持 | `fluid_voice_noteoff` / `key_mono_sustained` | 连奏中途的强制释放用 `fluid_voice_release` 绕过踏板；只有连奏段**最后一个**音的 noteoff 才受踏板保持（`fluid_synth_monopoly.c:526-528` 注释），下次断奏 noteOn 时再释放（`fluid_synth_monopoly.c:499`） |

边界的直接推论：monolist 说"n1 还按着"并不意味着存在 key==n1 的声部（n1 的声部早已迁移为 n2）；反过来，声部释放尾音期间列表里可能已无任何对应键。**按键状态是发声状态的输入，不是其镜像**；二者唯一的同步点是 noteOn/noteOff 事件处理函数。

---

## 2. 连奏回选与滑奏起点的关系

### 2.1 滑奏起点的选择逻辑

`fluid_synth_get_fromkey_portamento_legato`（`fluid_synth_monopoly.c:164-242`）在每次 mono noteOn 和回选 noteOff 时被调用，按优先级决定 `synth->fromkey_portamento`：

1. **CC 84（PTC, Portamento Control）优先一切**：若收到过 PTC，其值直接作为起点，并被立即消费清除（`fluid_channel_clear_portamento`，`fluid_synth_monopoly.c:169-173`）。
2. 否则，**滑音踏板（CC 65）踩下**时：起点取 `default_fromkey`（调用方传入；回选路径传入的是**被松开的音 n2**），无效则取 `prev_note`；再经滑奏模式过滤——`LEGATO_ONLY` 时断奏不滑、`STACCATO_ONLY` 时连奏不滑（`fluid_synth_monopoly.c:186-220`）。默认模式 `EACH_NOTE`（`fluid_chan.c:90`）不过滤。
3. 否则返回 INVALID_NOTE，无滑奏。

回选场景下 `default_fromkey` 恒有效（= 被松开的音），所以**只要滑音踏板踩着（或 PTC 指定），回选必然带滑奏，且起点名义上是被松开音的音高**。

### 2.2 滑奏在 DSP 侧的实际起点

`fluid_voice_update_portamento` 计算 `pitchoffset = Pitch(fromkey) - Pitch(tokey)` 与每缓冲步进 `pitchinc`（`fluid_voice.c:1260-1281`），而 `fluid_rvoice_set_portamento` 是**累加**语义（`fluid_rvoice.c:739-753`）：

```c
voice->dsp.pitchoffset += pitchoffset;   /* 叠加到当前残余偏移上 */
voice->dsp.pitchinc = -voice->dsp.pitchoffset / countinc;
```

`fluid_rvoice_write` 每缓冲把 `pitchoffset` 向 0 推进（`fluid_rvoice.c:372-394`）。因此：若 n1→n2 的滑奏尚未走完就松开 n2 回选 n1，新滑奏的偏移叠加在**当前残余偏移**之上——实际滑行起点是"此刻的实际音高"，方向反转、总时长重新按 fromkey→tokey 的距离和 PortamentoTime 计算。名义起点（n2 的键位音高）只参与偏移量计算，不要求声音已经到达那里。

### 2.3 接入方何时可将这段演奏视为"同一声音的连续移动"

以下**全部**成立时，源码保证回选是同一声部对象上的连续演变（音高、包络均不重启）：

1. 通道处于单音演奏（mono 模式或连奏踏板 CC 68 踩下，`fluid_chan.h:229-230`）；
2. 连奏模式为默认的 `MULTI_RETRIGGER`（模式 1）；模式 0 下旧声部释放、新声部起音，不是同一声音；
3. 松开的是**最后按下**的音，且松开后仍有键按住（触发回选而非 noteoff）；
4. 被回选音 n1 以其**原始力度**落在当前声部的乐器分区 key/vel 范围内（`fluid_synth_monopoly.c:675`）——越界则旧声部强制释放、新分区新起声部，声音身份中断；
5. （仅针对"音高连续滑动"这一更强判断）滑音踏板踩下或 PTC 有效，且滑奏模式允许（默认 EACH_NOTE 或 LEGATO_ONLY 下均允许连奏滑奏）。

满足 1–4 而不满足 5 时：同一声部延续，但音高是**跳变**到 n1（包络重起音、音高生成器直接更新），不是滑动。满足 1–5 时：同一声部、包络连续校正重起音、音高从当前实际位置滑向 n1——这是"同一声音连续移动"的最强形态。

还需注意 `fromkey_portamento` 存在 **synth 全局**（`fluid_synth.h:160`）而非按通道存储，且新声部在 `fluid_voice_init` 里也会读它启动滑奏（`fluid_voice.c:644-656`）——多通道并发时该值被各通道共享覆写，这是判断"滑奏起点属于哪个通道"时的证据边界。

---

## 3. 结论

- **回选的声音延续是"声部复用 + 分区门禁"**：松开的音若是最后按下音且列表非空，库把当前发声声部（`voice->key == 被松开音`）的音高/力度改写回被回选音，包络做幅度连续的重起音；这一切只在被回选音（按其原始力度）落入当前乐器分区时成立，否则旧声部强制释放、新分区重新起声部。
- **按键状态与发声状态解耦**：monolist 只记录按键顺序，声部只认 `(channel, key)` 瞬时匹配；回选目标、力度来自列表，延续与否来自分区，两者在 `fluid_synth_noteon_monopoly_legato` 一处汇合。
- **滑奏起点与回选独立但同点汇合**：滑奏开关/起点由 PTC、踏板、滑奏模式决定，与连奏检测器互不隶属；回选时名义起点是被松开音，实际起点因 `pitchoffset` 累加语义而是"当前实际音高"，保证音高轨迹无跳变。
- **听感判断的证据限制**：(a) "同一声音"结论依赖默认连奏模式 1 与分区包含关系，接入方无法仅从 MIDI 事件流推出，需知道通道的 legato mode 与 SoundFont 分区；(b) 非默认 tuning 下延续检查（原始键）与新声部分配检查（换算键）口径不一致，边界音高上行为可能分裂；(c) `fromkey_portamento` 为 synth 级共享状态，多通道场景下逐通道的滑奏起点归因不可靠；(d) 本报告基于静态阅读，未做运行时声学测量，包络"无缝"结论来自代码中的换算公式（`fluid_rvoice.c:595-611, 643-729`）而非实测。
