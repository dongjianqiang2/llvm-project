# EJIT 字段折叠规格与验收

适用范围：#286 的普通特化、保留维度和代表版本共享。本文规定业务如何标注、哪些读取应当消失、哪些必须保留运行时语义，以及如何验收。具体实现以同一分支的前端、runtime 和测试为准。

**判断单位是一个逻辑版本里的一次读取。** 例如 `cfg[cell].enable`：已知当前配置代次、对象和字段，且业务保证该字段在有效期内不变，JIT 就应在支持的寻址形式下用该版本的值替换读取。即使 `cell` 仍是运行时参数，也能折叠这个字段。反过来，知道了地址，不等于知道该地址上的值。

## 1. 先确定函数走哪条路径

Clang 选项 `-mllvm -ejit-multi-version-funcs=multi-version.cfg` 每行一个入口的精确链接名。**名单是普通多版本特化名单，不是合并名单。** 本文不用容易混淆的“穿透/不穿透”称呼。

| 初始化入口 | 名单内 | 名单外或未指定名单 |
| --- | --- | --- |
| `ejit_init_pgo` | 普通特化，不合并 | 普通特化，不合并 |
| `ejit_init_pgo_preserved` | 普通特化，不合并 | 保留维度，各版本独立生成 T2 |
| `ejit_init_representative` | 普通特化，不参与代表分组 | 保留维度，满足最终精确比较才共享 T2 |

- **普通特化**：可以把已知的 cell/TRP 维度实参替换为当前实例值，连带简化地址、传参和分支。不是把所有函数参数都变成常量。
- **保留维度**：编译器知道正在为哪个实例编译，可以据此读取授权字段，但不把实例号整体写死在 IR 里。仍需当前实例的地址、写入和调用必须使用真实维度。无用参数的使用可以被 LLVM 删除。
- **两者共同目标**：在相同授权、布局、有效期和可证明地址下，支持的配置字段应折出相同值。不要求两份 IR、汇编、分支数或耗时完全一致。

名单由定义入口的翻译单元写入注册记录，改名单要重编相关业务对象。空名单与未指定名单的路由相同，注册指纹可能不同；各核必须使用一致的产物。详见[名单、注册和链接](EJIT_SELECTIVE_MULTI_VERSION.md)。

## 2. 业务示例：配置判断和运行时数据共用一个地址

示例只展示业务侧声明和入口，初始化、填表及激活由调用方完成。使用与 #286 匹配的 EJIT Clang、头文件和 runtime。建议把未知属性当作编译错误。若编译器不认识 `ejit_group`，或前端仍输出 `ejit_period_arr` / `!ejit.may_const`，先核对工具链和内嵌 bitcode 版本，不要直接把旧名当作新名的别名。参见[前端属性与 IR 对照](../clang/test/CodeGen/ejit_new_attr_spellings.c)。

```c
#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"

struct Slot {
  EJIT_PERIOD_CONST uint32_t enable;
  uint32_t payload;
  uint32_t visits;
};
struct Cell { struct Slot slots[5]; };
EJIT_GROUP(cell) struct Cell g_cfg[6];

EJIT_ENTRY uint32_t ProcessCell(EJIT_DIM(cell) uint8_t cell,
                                EJIT_FREE_DIM uint16_t slot) {
  struct Slot *p = &g_cfg[cell].slots[slot % 5u];
  ++p->visits;
  if (p->enable == 0)
    return 0;
  return p->payload;
}
```

假设同一 cell 的五个槽位上 `enable` 都相同，cell 0 全为 0，cell 1 全为 1。配置在当前代次内稳定，表已注册且编译核可读。

| 观察点 | cell 0 的版本 | cell 1 的版本 |
| --- | --- | --- |
| `enable` 和只依赖它的判断 | 折为 0，删除判断和不可达的 payload 读取 | 折为 1，删除判断，仍读真实 payload |
| `++p->visits` | 更新 cell 0 的真实槽位 | 更新 cell 1 的真实槽位 |
| 保留维度时的地址 | 存活的访问仍按实际 cell 和 slot 寻址 | 同左，不能改用代表小区地址 |
| 能否共享最终代码 | 两个版本返回逻辑不同，不能共用同一份无分派代码 | 有相同最终身份的其他成员才可复用 |

若去掉 `EJIT_FREE_DIM`，且无法用其他证据确定槽位或值，`slot % 5` 只能说明下标范围；不要求把 `enable` 折成槽位 0 的值。若五个槽位实际不同，就不能给这个用途声明 `EJIT_FREE_DIM`。

## 3. 折叠的共同前提

1. **授权**：业务用 `EJIT_PERIOD_CONST` 声明稳定字段。当前 IR 的直接标记是 `!ejit.period_const`；部分标记丢失时，可用同一对象的字段偏移、布局和访问宽度恢复。具名注册的公共指针槽另有规则，见 P1。仅有 C 的 `const`、`nonnull`、`dereferenceable`、TBAA、对齐或值域不构成授权。
2. **身份和有效期**：能找到正确的注册对象或有效绑定，能确定所需的维度和代次。不同 period 即使实例编号相同也不能互相替代。更改配置、重绑或释放对象前，按生命周期协议停用旧版本，同步在途调用及编译读取，更新完成再激活。内置 `static` 按其约定的整个生命周期保持稳定。
3. **可读性**：编译核能读到正确的对象；地址计算、完整读取宽度、边界、布局和目标字节序均合法。必须覆盖编译时可能读取的分支，不只覆盖触发编译的那次调用。地址越界后再绕回、溢出或 poison 不能作为证明。
4. **值唯一**：同一版本内，该读取的所有可达候选都能合法求值且结果相同，或有明确的跨槽位不变承诺。不同逻辑版本之间不要求值相等。采样频率、首个槽位碰巧相同、指针非空都不是该承诺。
5. **可替换**：仅处理普通非 volatile、非 atomic 的读取。保留维度的标量路径支持至多 128 位整数、float、double 以及默认地址空间中能用本机整数表示的指针；具体读取路径仍需满足布局和宽度限制。不承诺整向量或聚合对象折叠。

若证明不足，保留读取或等价的动态计算；不得为了提高合并率用 0、首个 cell、最热分支或上次快照代替。下文的“保留”不阻止 LLVM 独立证明后做死代码删除、公共子表达式消除等常规优化。

## 4. 场景清单

以下“应折叠”均以第 3 节为前提。表中的 `flag`、`gain`、`bits` 表示已授权配置字段，`payload` 表示普通动态字段。

### 4.1 对象、维度和下标

| 编号 | 源码或 IR 形态 | 预期行为 |
| --- | --- | --- |
| F1 | `g_cfg[cell].gain`、`g_trp[trp].flag`、已登记的嵌套成员 | 按当前 cell/TRP 的真实值折叠。不能只支持实例 0；用 0、1、5 分别验，其他实例的字段不替代当前值。 |
| F2 | 注册的 `static` 配置对象、固定字段偏移 | 无需额外 cell/TRP 参数。配置开关能折；普通可写全局、仅地址固定的字节不能据此折。静态指针的 count=0 登记只覆盖该规则下的首元素。 |
| F3 | `g[cell].slots[slot % 10].flag`、`g[trp * N + slot % N].bits` | 行身份、步长和字段可证明，slot 有有效零值见证时，应折字段。保留动态 payload；不可把相邻行当作本行。 |
| F4 | `urem` 后接 `zext/shl` 或窄位 `mul/zext`，再接字节 GEP | 与合法的结构体寻址同判。令 `i = slot % 5`，代表偏移为 `i * 128`、`i * 1240 + 9`、`i * 184 + 14`；另测 `slot % 10` 选元素后取偏移 344。乘数不是 2 的幂不构成拒绝理由。 |
| F5 | `slot = input->slot` 后取模，或局部 offset | 用已标注的局部整数作为零值见证时，应折授权读取。普通 load 出来的 slot 不会自动获得此资格。不能把同源、未标注的其他用途一起改成 0。 |
| F6 | `if (flag)`、`(bits & 131072) != 0`、布尔截断 | 先折对应的 i8/i64 等字段。判断完全由常量决定时，优化后不应再依赖该读取；混有动态条件时仅化简确定部分。 |
| F7 | `n = cfg->count; for (...) sum += cfg->weights[i]` | count 可先折。若展开暴露了固定下标，后续轮次应继续折已授权元素。不能假设每个循环必展开，也不能把任意循环变量当作常量。 |

**零值见证的含义**：只在为某个授权读取计算代表地址时，临时按该自由维度为 0 求值。业务保证所有合法值对应的字段相同，且按 0 计算的地址也有效。它不是一个新的版本维度，不改写真实参数。即使运行时 slot 从 1 开始，`slot - 1` 在见证为 0 时越界也不得折叠。

```c
// slot 不是入口参数，而是从 input 的字段加载。
const uint16_t slot EJIT_FREE_DIM = input->slot;
uint32_t flag = g_cfg[cell].slots[slot % 5u].enable;
uint32_t data = g_cfg[cell].slots[slot % 5u].payload;
```

局部标注用于带受管维度的入口内已初始化的整数局部量，不能被修改、取地址或逃逸。不跳过初始化表达式的副作用。需要能生成局部标记的 Clang 和匹配的 runtime，旧 bitcode 不会因只换库而补上标记。见[参数 free_dim](EJIT_FREE_DIM.md)、[局部 free_dim](EJIT_LOCAL_FREE_DIM.md)。

### 4.2 根指针、间接读取和形参

把 `p = g_cfg_ptr; q = p[cell].child; return q->gain;` 拆成三次读取。**每一层分别判定**，不把整个表达式归成“支持指针”或“不支持指针”。

| 编号 | 场景 | 应折叠的部分 | 不能据此推导 |
| --- | --- | --- | --- |
| P1 | `load ptr, ptr @g_cfg_ptr`，直接读取具名注册的稳定公共指针槽 | 注册与元数据形态匹配，槽宽、边界和表示合法时，公共根值可直接替换，不要求这条 load 另带字段标记或入口有同名维度。 | 不能把某个 cell 的偏移也固化到共用根里；不能把普通未注册全局指针按此处理。 |
| P2 | `p[cell].child` 是指针字段 | 选择的是当前真实成员，指针字段有明确授权，或可由登记布局恢复授权时，能折指针值。合法的空指针值可用于判空。 | 不能用自由维度的 0 来选择一个真实返回或传给其他函数的指针；空指针不能继续解引用。 |
| P3 | `q->gain`、多级指针链 | 每一跳来源清楚，子对象另有可读范围且最终字段获授权，才应折字段值。 | 根可读不代表子对象可读；无边界的间接子对象、未授权的 payload、未知指针表选择仍需动态处理。 |
| P4 | `EJIT_BOUND_PTR(cell) const struct Config *p` | 绑定到匹配的 `EJIT_DIM(cell)`，对象类型完整、描述符有效，按受管字段和范围折 `p->gain`。 | 绑定传递的是地址和范围，不是深拷贝；不自动授权嵌套指针。普通结构体指针和 `const void *` 强转都没有该绑定。 |
| P5 | `load i8, ptr inttoptr (...)`、`&g[cell].slots[i]` | 能追溯到合法对象、完整字段和有效读取时才折值。仅取地址时没有字段 load 可折。 | 只看到绝对地址，不能推断对象归属、内容恒定或字段已经折叠。 |

**指针范围怎么判**：

- 已给显式边界，或从分配器发现有效范围，按严格路径检查。显式约束优先，不能因严格检查失败就改走未知范围路径。重叠别名约束、过期登记、跨字段宽读都要检查。
- 仅在分配大小未知且满足[指针见证约定](EJIT_POINTER_WITNESS_FALLBACK.md)时，允许从有登记的根和布局证明具体元素内的字段。固定非零外层元素也可支持，但须保留能追溯到首元素的地址链及固定选取证据，业务保证从起点到所选完整元素均可读。不能拿一段已经偏移的裸地址按步长猜归属。
- 保留维度时可先处理字段，推迟公共根替换，以免丢失字段所属对象。Baseline/T2 的最后一轮可仅替换已验证的公共根，保留未解决的动态访问。不要拿中间轮的根拒绝数当最终残留数。
- 公共根读取不选择成员。缺少入口同名 period 时，已验证根上的部分常量偏移和轻量见证路径仍可用；显式边界字段、普通对象和 bound_ptr 仍按各自依赖检查，不能用 cell 身份冒充 TRP。

详见[注册根与字段](EJIT_PRESERVED_ROOT_CONTRACT.md)、[严格范围](EJIT_POINTER_PERIOD_STRICT_SPEC.md)、[形参绑定](EJIT_BOUND_PTR.md)。

### 4.3 分支、PHI、select 和跨函数

| 编号 | 场景 | 预期行为 |
| --- | --- | --- |
| C1 | `if (x) use(a[i].flag); else use(a[i].flag);` | 两个独立读取各自判定。两处均有相同授权和地址证明时，都应消掉对该字段的动态依赖。只一处没标记，不能说它已经折叠。 |
| C2 | `p = cond ? a : b; v = p->flag`，或等价非循环 PHI | 两个来源均合法、都读到 0 时，应折成 0；读到 0 和 1 时，不能把合流后的 v 折成同一常量。某一边不可读或缺授权也不能全折。 |
| C3 | 同一条件选择指针和偏移，或同一合流块内多条 PHI | 对应同一条件或同一前驱的选择必须配对。独立条件按可达组合判断。普通特化和保留维度均覆盖受支持的 PHI/select 形态；循环携带、超出 16 个候选或分析预算时保留。 |
| C4 | `i = cond ? 1 : load(arg + 17)`，已知 `i < 18`，访问 `base + i * 6200 + offset` | 范围检查不是具体下标。不能擅自取 1 或 0。只有额外证据能确定这次读取或证明所有候选值相同才折；不要求自动复制分支只优化一路。 |
| C5 | 入口经多层 helper 取配置，或 helper 返回指针 | 内联后按同一规则处理；未内联时须有可证明的一致调用上下文。保留维度分析中，单纯的 `llvm.used` 留存不等于真实调用。存在递归、外部调用者、地址逃逸或绑定冲突时，不能向共享 helper 强行传播单一实例。 |

局部 `free_dim` 标记只作用于经过该标记的值。标在一条入边，不能授权另一条动态入边；若标记合流后的局部变量，业务必须能对整个合流结果履行零值见证承诺。以上不意味着运行时会遍历整张表来检查相等性。

## 5. 折叠、采样与合并分别验收

| 层次 | 验收问题 | 不能用来代替的证据 |
| --- | --- | --- |
| 字段折叠 | 当前逻辑版本是否用正确的值代替目标读取，相关判断是否化简，动态字段和副作用是否正确？ | `!ejit.period_const` 或历史 `may_const` 审计标记消失、根变成 `inttoptr`、少了一条汇编 load。 |
| 在线 PGO | 正常采样会话是否完成 64 次有效 T1 采样，随后生成、发布并实际进入 T2？ | 业务调用 64 次、仅出现编译成功日志、只看到 T1。默认间隔 10，未抽中的调用走 AOT，不消耗采样配额。 |
| 物理共享 | 有资格的成员是否复用同一份最终 T2，且实际完成发布？ | `CANDIDATE_MATCH`、所有配置值相等、IR 或归一化机器码 hash 相同。 |

代表模式先为候选分组，再对最终产物做精确比较。不同候选组仍可能得到相同的 T2。共享需要满足作用域、实际符号绑定和规范化最终 IR 等完整身份检查，以及资源和生命周期限制。**不以配置值或 hash 代替最终比较，也不靠新增 switch 合并不同逻辑。**

### 六小区验收样例

单入口、六个实例、记录步长 1344 字节，测试函数只返回授权字段；其余数据不同但不可影响结果。假设所有版本均已编译完成、无额外身份差异且资源充足：

| 输入 | 预期 T2 结果 | 代表模式预期物理份数 | 不共享的对照组 |
| --- | --- | --- | --- |
| 六个字段均为 0 | 六个逻辑版本均等价于 `return 0` | 1 份，另外 5 个复用 | 6 份 |
| 前五个为 0，最后一个为 7 | 分别返回 0 和 7 | 2 份，另外 4 个复用 | 6 份 |
| 字段相同，但代码还返回不同的其他常量或使用不同绑定 | 各自行为必须正确 | 按完整身份划分，不强求 1 份 | 独立生成 |

若六个实例是一个采样组，只需该组完成一次 64 次采样；若独立采样，不能由最终物理份数反推当初的采样组数。验收还须换代重测：停用、同步、改配置再激活，新版本读取新值，不能沿用上一代常量。

## 6. 上板定位一次未折叠读取

以编译核 6、业务核 16 为例。以下是已有调测接口，按需使用，不是新增的初始化步骤。确认包保留对应诊断和 IR 采集功能（`EJIT_DUMP_SUPPORT`），各核按同一配置完成注册和初始化。

**6 核，初始化后、激活或触发编译前**：

```text
ejit_print_version_policies
ejit_print_func_meta "ProcessCell"
ejit_dump_func_ir "ProcessCell"
ejit_fold_snapshot_config 1,0
```

第一条列的是普通多版本名单，不是所有函数的实际执行记录，需结合入口判断。最后一条可选，启用编译核快照和版本 hash，默认快照预算 64 MiB；重新配置会重置快照，不能补采旧版本。性能基准轮次不要混入大批量诊断。

**16 核**：按业务正常激活，覆盖目标 cell/TRP 和多个 slot。验证结果、写入位置和透传参数与 AOT 一致。等待目标版本发布并在业务核实际命中 T2，不能只按时间或总调用次数推算。

**6 核，采集完成后**：

```text
ejit_print_dumped "ProcessCell"
ejit_print_fold_snapshot_summary "*"
ejit_print_fold_snapshot_values "ProcessCell",0,0
ejit_print_fold_snapshot_diff "ProcessCell",0,0
ejit_print_version_hashes "ProcessCell",0,0
```

1. 看目标字段的地址链、读取及使用者，而不是统计整个函数的 load 数。相同函数名的文本 dump 只留最近捕获的 Baseline/T2，不能代表所有成员。诊断 ASM 是重新生成的文本，不是已链接指令的反汇编。
2. 快照看每个成员被替换的字段、偏移和值。BASE 是同一比较范围内首个成功完成的 T2，不一定是 cell 0。明细参数为名称、原始行起点、条数；条数 0 打印其余全部。缺记录、溢出、单侧出现都不能当作相等或漏折叠的证明。
3. 物理共享看已捕获 T2 的实际复用关系；归一化 hash 只用于辅助对比。汇总不含未完成的所有业务组合，也不能证明已经上核执行。先核对覆盖的 cell/TRP，再报合并率。

若仍有残留，在启用 `EJIT_DIAG_ENABLE` 的包上查看编译核 level 2 的 `preserved-fold-summary` 和 `preserved-root-finalize`。前者按函数、按 pass 调用统计；后者的 `stable_pointers` 是根替换，不是新增字段数。不要把多轮计数相加当作最终站点数。

| 现象或拒绝原因 | 优先核对 |
| --- | --- |
| `no-root-gv` | 这一条查找没有找到全局根。检查是否已变成绝对地址、形参、间接指针，是否被其他路径或后续轮次处理。不是最终根因判决。 |
| `gv-not-period-registered`、`witness-root-not-registered` | 编译核注册表、入口元数据、同名对象和声明形态是否一致；必要时用 `ejit_print_registry`。 |
| `missing-lifecycle-dependency`、`untracked-pointer-element` | 当前版本所属 period、真实行号、代次和字段所需依赖是否对得上。 |
| `missing-or-invalid-pointer-layout`、`layout-or-field-unauthorized` | 业务对象是否用匹配的 Clang 重新生成；字段标记、元素步长、偏移与读取宽度是否匹配。 |
| `explicit-alias-bounds`、`child-range-or-gep-rejected` | 边界覆盖的是指针槽还是所指对象；子对象是否可读；中间 GEP 是否越界。 |
| `phi-values-differ`、`outside-preserved-closure` | 各入边的真实字段值和实际调用者。不要通过补无关标注强行消除差异。 |

提交漏折叠问题时，最小证据是：包版本、初始化入口和名单状态、目标版本和代次、字段授权与登记方式、从根到读取及使用者的 IR、对应拒绝摘要。可以匿名化，但保留同一对象的对应关系、偏移、宽度、分支和索引来源。

## 7. 回归用例索引

| 验收项 | 仓库入口 |
| --- | --- |
| 三种入口、名单内外、64 次采样和 T2 | [EJitRepresentativeRuntimeTest.cpp](../llvm/unittests/ExecutionEngine/EJIT/EJitRepresentativeRuntimeTest.cpp) 中的 `EJitSelectiveRuntime` |
| F1/F2/F6：配置判断删除，动态读写和参数保留 | [EJitPreservedDimsTest.cpp](../llvm/unittests/ExecutionEngine/EJIT/EJitPreservedDimsTest.cpp) 中的 `ScalarFoldEliminatesGuardedTraceCalls`、`RealGenUseAndDynamicStores` |
| F3/F4/F5：非零 cell、%5/%10、128/1240/184 步长 | [指针见证板测 C](../ejit_test/ejit_pointer_witness_sre_test.c)、[局部自由维度板测 C](../ejit_test/ejit_local_free_dim_sre_test.c)、[错误行和范围反例](../llvm/unittests/ExecutionEngine/EJIT/EJitPreservedAddressTest.cpp) |
| F7/P4：绑定形参、循环展开后再次折叠 | [严格指针板测 C](../ejit_test/ejit_pointer_period_sre_test.c)、[EJitPointerPeriodTest.cpp](../llvm/unittests/ExecutionEngine/EJIT/EJitPointerPeriodTest.cpp) 中的 `PreservesBoundPointerContextAfterLoopUnrolling` |
| P1 至 P5、C2/C3：多级指针、等值和异值、两种 pass | [EJitPreservedPointerTest.cpp](../llvm/unittests/ExecutionEngine/EJIT/EJitPreservedPointerTest.cpp) 中的 `MatchedPipelineMatrix`、`OrdinarySelectChecksAllAuthorizedArms`、`Real64SampleT2Comparison` |
| C4/C5：非法候选、循环和非封闭调用 | [PHI 反例](../llvm/unittests/ExecutionEngine/EJIT/EJitPhiWitnessTest.cpp)、[调用边界反例](../llvm/unittests/ExecutionEngine/EJIT/EJitPreservedEntryTest.cpp) |
| 不同候选组可在最终 T2 共享 | [EJitPreparedCodeTest.cpp](../llvm/unittests/ExecutionEngine/EJIT/EJitPreparedCodeTest.cpp) 中的 `SixCandidateGroupsCanShareFinalZeroAfterPGO` |

新增折叠形态时，同时补同值正例、异值或无授权反例、保留运行时副作用的断言。涉及版本身份时，另补真实 T1 到 T2 及共享/不共享对照。测试索引不是产品上板通过记录。

更多调测细节：[保留维度拒绝原因](EJIT_PRESERVED_FOLDING_DIAGNOSTICS.md)、[字段快照](EJIT_FOLD_SNAPSHOTS.md)、[版本 hash](EJIT_VERSION_HASH_DIAGNOSTICS.md)。
