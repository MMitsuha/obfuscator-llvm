# LLVM Obfuscator

> Annotation-driven LLVM pass plugin for code obfuscation. The engine is the
> merged [xollvm](https://github.com/und3ath/xollvm) (LLVM 22/23, new pass
> manager, **no LLVM source edits**); the classic obfuscator-llvm invocation
> styles keep working through a compatibility layer
> (`src/registration/LegacyCompat.cpp`). Works with clang, `opt`/`llc`, and
> Rust via `rustc` IR export / cargo wrapper.

面向 C/C++ 与 Rust 的 LLVM 代码混淆 pass 插件。引擎为合并后的
[xollvm](https://github.com/und3ath/xollvm)(LLVM 22/23、new pass manager、
**无需修改 LLVM 源码**),经典 obfuscator-llvm 的调用方式通过兼容层继续可用。
本仓库相对上游的改动见 [docs/XOLLVM-MERGE.md](docs/XOLLVM-MERGE.md)。

## 特性

- **两种驱动方式**
  - **Annotation-driven**(xollvm 原生):用
    `__attribute__((annotate("obf: ...")))`(或 `OBF()` 宏)标记函数,
    **只混淆被标注的函数**,其余原样保留;
  - **Legacy**(经典接口):`-passes=bogus`、`LLVM_OBF_*_PASSES` 环境变量、
    `-bcf_prob` / `-split_num` 等参数仍然模块级全局生效,无需注解。
- **13 个混淆 pass**(见下表):控制流、算术、常量、字符串、调用、
  反 Decompiler、代码虚拟化等。
- **C/C++**:`clang -fpass-plugin=` 一步完成;或用 `opt` 处理预生成 IR。
- **Rust**:`rustc` 不加载 LLVM 插件,因此对 rustc 导出的 IR 做混淆 ——
  提供 [`rust-obf.sh`](scripts/rust-obf.sh) 一键脚本与
  [cargo `rustc-wrapper` 集成](examples/cargo-demo/README.md)。
- **可复现输出**:固定种子(`LLVM_OBF_SEED` / `-obf-seed=`)即可复现
  全部随机变换与加密材料。
- **自带验证**:回归矩阵、VM 差分探针、xollvm 运行时测试套件
  (见[测试与验证](#测试与验证))。

## Pass 一览

| pass ID           | 经典名               | 作用                                                     |
| ----------------- | -------------------- | -------------------------------------------------------- |
| `bcf`             | `bogus`              | 插入不可达 "altered" 基本块与不透明判定(opaque predicates) |
| `substitution`    | `substitution`       | 将 `+ - & \| ^` 改写为等价但更复杂的指令树              |
| `split`           | `split-basic-blocks` | 在随机位置切分基本块,打散 CFG                            |
| `flattening`      | `flattening`         | 将函数 CFG 折叠为单一 dispatch 循环                      |
| `mba`             | —                    | 整数表达式的混合布尔算术(MBA)改写                       |
| `constenc`        | —                    | 把标量常量加密为运行时不透明构造                         |
| `sdiff`           | —                    | volatile 槽位掩码,抵抗局部化简                           |
| `vcall`           | —                    | 用合成 vtable 将直接调用虚拟化                           |
| `shield`          | —                    | 后加固阶段的 volatile 屏障与不透明恒等式                  |
| `adec`            | —                    | 反 Decompiler:indirectbr 跳板、内联汇编垃圾、指针别名   |
| `vm`              | —                    | 代码虚拟化:把函数体编译为私有字节码流                     |
| `strenc`          | —                    | 模块级:加密字符串字面量(ChaCha20/AES 就地 stub)        |
| `fmerge`          | —                    | 模块级:合并共享 `group=` 标签的函数                      |

## 快速上手

### 1. 构建插件

前置条件:**LLVM 22 或 23**(本仓库在 23.1.7 上验证)、`clang`
(构建期把 `src/aes_stub/` 编译为位码并嵌入插件)、`python3`。

仓库自带脚本,自动探测 LLVM 安装(Homebrew、`PATH` 上的 `llvm-config`、
常见前缀):

```sh
./scripts/build.sh                  # Release;--help 列出全部选项
./scripts/build.sh -t Debug --clean # 全新 Debug 构建
```

也可以直接驱动 CMake:

```sh
git clone https://github.com/MMitsuha/obfuscator-llvm.git
cd obfuscator-llvm
cmake -G Ninja -B build -S . -DLLVM_DIR=/path/to/llvm/lib/cmake/llvm
cmake --build build
```

产物为 `build/libLLVMObfuscator.dylib`(macOS)/ `build/libLLVMObfuscator.so`
(其他平台),供 **clang**(`-fpass-plugin=`)、**opt**(`-load-pass-plugin=`)
和 **llc** 加载。

> **链接说明**:Homebrew 等同时提供静态库与 umbrella 共享库的发行版,
> 若插件链接到静态 `LLVMCore` 而宿主工具运行在 `libLLVM.dylib` 上,
> 进程内会出现两份 LLVM 全局状态(pass 注册表按地址查找),表现为
> `LowerSwitchPass::run` 之类的莫名崩溃。`CMakeLists.txt` 已优先选择
> 共享库,仅在源码构建时回退到组件库。详见 [docs/BUILD.md](docs/BUILD.md)。

### 2. C/C++

给要混淆的函数加注解(宏来自
[docs/obf_annotations.h](docs/obf_annotations.h),非 clang 编译器下展开为空):

```c
#include "obf_annotations.h"

OBF("mba(prob=60), bcf(prob=40,loop=1), split")     /* 日常加固 */
int checksum(int x) { ... }

OBF_MAX                                              /* VM + 全家桶,重度 */
int license_ok(const char *key) { ... }
```

**clang 一步到位**(无需 `opt` 往返):

```sh
clang -O2 -fpass-plugin=build/libLLVMObfuscator.dylib \
      -mllvm -enable-obfuscation hello.c -o hello
```

**opt 流程**(先导出 IR,再混淆):

```sh
clang -O1 -S -emit-llvm hello.c -o hello.ll

opt -S -load-pass-plugin=build/libLLVMObfuscator.dylib \
    -passes=obfuscation -obf-seed=1 hello.ll -o hello_obf.ll

llc -filetype=obj hello_obf.ll -o hello_obf.o
clang hello_obf.o -o hello_obf
```

不想写注解时,用 `-obf-all` 把同一套语法应用到**模块内所有已定义函数**:

```sh
opt -S -load-pass-plugin=build/libLLVMObfuscator.dylib -passes=obfuscation \
    -obf-all="mba,bcf,split,flattening" hello.ll -o hello_obf.ll
```

诊断:`-passes=obf-dump-config`(解析后的配置)、`-passes=obf-metrics`
(输出 metrics.jsonl)。注解语法与全部参数见
[docs/USER.md](docs/USER.md)。

> 经典接口同样可用:`-passes="bogus,substitution,split-basic-blocks,flattening"`、
> `LLVM_OBF_SCALAROPTIMIZERLATE_PASSES` 等插入点环境变量、`-bcf_prob` 等
> 旧参数。注意 `vm` 不能放在函数级插入点(会破坏 clang 的 LazyCallGraph),
> 详见下文[已知限制](#已知限制)。

可运行示例:[examples/cpp-demo](examples/cpp-demo/README.md) —— 一个带注解的
C++ 许可证校验器,`build.sh` 同时演示 clang 流程、`opt` 往返与 `-obf-all`。

### 3. Rust

`rustc` 不加载 LLVM pass 插件,所以混淆作用于 rustc 导出的 IR。

**一键脚本** —— [`scripts/rust-obf.sh`](scripts/rust-obf.sh) 包装整个往返:
把 `fn main()` 改写为 `#[no_mangle] pub extern "C" fn`、其余代码编为单一
library crate、混淆 IR、链接生成的 driver;`--verify` 会额外构建未混淆
版本并比对输出:

```sh
./scripts/rust-obf.sh --verify -O 0 -o myprog_obf myprog.rs
```

**cargo 集成** —— [`scripts/cargo-obf-wrapper`](scripts/cargo-obf-wrapper)
是标准的 [`rustc-wrapper`](https://doc.rust-lang.org/cargo/reference/config.html#buildrustc-wrapper),
配置后普通 `cargo build` 即自动混淆 binary crate(library、proc-macro、
build script 一律直通;任何失败都**降级为普通构建**,绝不弄坏 `cargo build`):

```toml
# .cargo/config.toml
[build]
rustc-wrapper = "/absolute/path/to/obfuscator-llvm/scripts/cargo-obf-wrapper"
```

可运行示例:[examples/cargo-demo](examples/cargo-demo/README.md) ——
无依赖的序列号校验器,含排错文档(stale `target/`、相对路径解析、
`rust-objcopy` 修复);`LLVM_OBF_CARGO_*` 环境变量清单与调参方法见
[cargo-obf-wrapper](scripts/cargo-obf-wrapper) 头部说明。

## 仓库结构

```
.
├── CMakeLists.txt          插件构建(可选 dummy 插件)
├── include/                公开头文件(llvm/Transforms/Obfuscator/**)
├── src/
│   ├── registration/       PluginEntry.cpp + LegacyCompat.cpp(经典接口兼容层)
│   ├── passes/             12 个混淆变换,一文件一 pass
│   ├── vm/                 代码虚拟化引擎(VMPass_*)
│   ├── adecomp/            反 Decompiler 技术/gadget 后端
│   ├── support/            共享设施(RNG、opaque predicates、metrics、报告)
│   ├── pipeline/           配置 / 选项 / 注解分析 / 编排
│   └── aes_stub/           AES-CTR/ChaCha20 运行时 stub(编译为位码嵌入插件)
├── scripts/
│   ├── build.sh            构建插件(自动探测 LLVM)
│   ├── rust-obf.sh         单文件 Rust 一键混淆
│   ├── cargo-obf-wrapper   cargo rustc-wrapper 集成
│   ├── verify.sh           回归矩阵(C + Rust × 全部 pass)
│   ├── verify-cargo.sh     cargo wrapper 端到端检查
│   ├── vm-probe.sh         VM 虚拟化差分探针
│   └── run-xollvm-tests.sh xollvm 运行时测试套件
├── tests/                  测试套件与报告工具(python)
├── examples/
│   ├── cpp-demo/           带注解的 C++ 示例(clang 流程)
│   └── cargo-demo/         开箱即构的 cargo 项目(Rust)
├── docs/                   用户指南、构建、各 pass 深度文档、注解速查表
└── LICENSES/               第三方许可(xollvm、obfuscator-llvm)
```

## 测试与验证

```sh
./scripts/verify.sh            # 每个 pass 单独与组合,C/Rust 双前端,
                               # 并要求混淆前后输出逐字节一致
./scripts/verify-cargo.sh      # cargo wrapper 端到端(binary 混淆、
                               # library/proc-macro/build script 不混淆)
./scripts/run-xollvm-tests.sh  # 上游 xollvm 运行时测试套件
./scripts/vm-probe.sh          # VM 虚拟化差分探针
```

## 已知限制

- **`vm` + 变参调用**:上游 VM call handler 对变参调用点的 marshaling
  有误,本仓库加了防御 —— 含变参调用的函数**保持原生**不虚拟化
  (`src/vm/VMPass_Emitter.cpp` "Vararg-call guard")。
- **`vm` 反调试绑定在非 Windows 平台门控失败**:`vm_bindadeb_ctor_present`
  套件检查 Windows API `IsDebuggerPresent`,macOS/Linux 上报 gate failure
  (上游问题,非合并回归)。
- **`strenc` 保留漏洞**:字符串指针被作为实参传递时仍会加密;callee 把
  实参指针保留到调用之后、或让栈槽地址逃逸的代码会拿到悬垂指针。被返回、
  存入非本地内存或全局初始化器的指针会被检测并保留明文
  (`stringPointerEscapes`, `src/passes/StringEncryption.cpp`)。
- **`flattening` 跳过不收敛函数**:SSA demote-to-stack 级联不终止时
  (上游 bug,invoke/landingpad 形态)函数保持原样而非挂死,见
  [docs/XOLLVM-MERGE.md](docs/XOLLVM-MERGE.md)。
- **`vm` 与 `flattening` 互斥**(都重构 CFG),pipeline driver 已强制;
  每个函数二选一。
- **`vm` 不能用于 clang 的函数级插入点**(`LLVM_OBF_PEEPHOLE_PASSES` 等):
  虚拟化向模块追加引擎函数会破坏 CGSCC pipeline 的 LazyCallGraph,请求时
  会跳过并给出一次性 `obf-compat:` 警告。改用模块级插入点或
  `-mllvm -obf-all=vm`。

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/USER.md](docs/USER.md) | 注解驱动用法:语法、全部参数、报告、排错 |
| [docs/obf_annotations.h](docs/obf_annotations.h) | 可直接拷贝进项目的 `OBF()` 宏速查表 |
| [docs/BUILD.md](docs/BUILD.md) | 构建细节(插件 / 静态扩展两种形态) |
| [docs/VM.md](docs/VM.md) · [docs/FMERGE.md](docs/FMERGE.md) · [docs/whole-program.md](docs/whole-program.md) | pass 深度文档 |
| [docs/XOLLVM-MERGE.md](docs/XOLLVM-MERGE.md) | 本仓库相对上游 xollvm 的改动 |
| [docs/ANDROID_NDK.md](docs/ANDROID_NDK.md) | Android NDK 交叉编译 |
| [docs/DEV.md](docs/DEV.md) · [docs/TESTS.md](docs/TESTS.md) | 开发 / 测试说明 |

## 致谢与许可

项目始于 [HEIG-VD](https://heig-vd.ch/international) 信息安全组的
[Obfuscator-LLVM](https://github.com/obfuscator-llvm/obfuscator)。
xollvm 合并后,插件引擎为 [und3ath/xollvm](https://github.com/und3ath/xollvm)
(Apache-2.0 WITH LLVM-exception,见
[LICENSES/LICENSE-XOLLVM.TXT](LICENSES/LICENSE-XOLLVM.TXT));保留下来的
经典代码(scripts、工具链、原始 pass 谱系)沿用
[Obfuscator-LLVM license](LICENSES/LICENSE-OBFUSCATOR.TXT)。