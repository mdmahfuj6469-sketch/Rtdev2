# NH driver — 4.14.186 (double-flash safe)

这份包处理的是你发来的 `4.14.186.sh`（里面 base64 嵌了一个 arm64 的 ko，
`vermagic = 4.14.186-perf-g9be022c0d-dirty`，模块名 `5.10_A12`）。

结论先说：**那个 ko 本身能跑，双刷（跑两次脚本）之后“不开机/不重启”的问题
出在脚本和模块的错误处理上**。包里两样都修了。

---

## 1. 拆开看了什么

从 `4.14.186.sh` 里把 base64 解出来（194,128 字节，ELF aarch64 relocatable），
反汇编 + 符号表确认：

| 项 | 参考 ko |
|---|---|
| vermagic | `4.14.186-perf-g9be022c0d-dirty SMP preempt mod_unload modversions aarch64` |
| 模块名 | `5.10_A12` |
| 设备 | `/dev/<6 位随机大写字母>`（字母表 `ABCDEFGNY`），**0600 root:root** |
| 设备类 | class 名 = 同一个随机名 |
| ioctl | 只实现了 **0x801 读 / 0x802 写 / 0x803 模块基址**，其它返回 `-EINVAL` |
| 读写方式 | 手动走页表翻译 + `ioremap_cache` |
| 卸载 | `device_destroy/class_destroy/cdev_del/unregister_chrdev_region`，正常 |

## 2. 双刷之后为什么“重启不了”

查到两处实锤：

### (a) 脚本：insmod 一失败就 20 秒后强行 `reboot`

原脚本：

```sh
ERROR_MSG=$(insmod "$TEMP_MODULE" 2>&1)
if [ $? -eq 0 ]; then
  echo "操作成功"; rm -f "$TEMP_MODULE"
else
  echo "刷入失败，请重启手机后再试一次"
  sleep 20
  reboot          # <-- 这里
fi
```

第一次刷成功以后，模块就一直在内核里（模块名 `5.10_A12`）。
**第二次刷，`insmod` 必然失败：`File exists`（模块已加载）**，脚本却不区分原因，
直接走 else 分支 → 20 秒后等于自己按了重启。

* 你在终端里连着刷两次 → 手机被脚本强制重启（看着像“卡住/不重启”）；
* 更糟的是如果这个脚本被放进开机自启（`service.d` / `post-fs-data.d` 之类），
  开机时跑第二次 → 又 reboot → **无限重启**，也就是“开不了机”。

### (b) ko 的错误处理会破坏内核模块链表

反汇编 `.init.text` 里 `device_create()` 失败的收尾（偏移 0x1a8 ~ 0x254）：

```
printk("设备创建失败")
class_destroy()
cdev_del()
unregister_chrdev_region()
remove_proc_entry("", NULL)      ; 这两个 proc 条目从来没创建过
remove_proc_entry("", NULL)
list_del(&THIS_MODULE->list)     ; ← 自己把自己从 modules 链表中摘掉
kobject_del(&THIS_MODULE->mkobj) ; ← 删掉自己的 kobject
return -err                      ; init 返回失败，内核接着 free_module()
```

init 失败后内核会走 `free_module()`，而模块自己已经把 `THIS_MODULE->list`
拆了、kobject 也删了 —— 模块链表的 bookkeeping 对不上。这类不一致不会当场
一定崩，但会在后续的模块操作 / 重启时表现为挂死、重启卡住。

另外 `remove_proc_entry("", NULL)` 两次也是没用的调用（那两个 proc 条目
根本没创建）。

## 3. 修了什么

### `nh_loader_safe.sh`（自解压 loader，直接能用）

* **永远不 reboot**。任何失败只打印原因并退出。
* **幂等**：先看 `/proc/modules`、`/sys/module/5.10_A12`、以及 `/dev` 里
  有没有那个 6 位设备节点；已经装过就直接说 “already loaded” 退出 0，
  不会再 insmod 第二次。
* 校验 `uname -r` 是否等于 `4.14.186-perf-g9be022c0d-dirty`（不一致就不装，`--force` 跳过）。
* insmod 失败按真实错误给判断：`File exists` / `Exec format error`（vermagic 不符）
  / `Invalid argument`（modversions CRC 不符）/ `Operation not permitted`（签名 / SELinux）。
* `--status` 看当前状态，`--unload` 用 `rmmod 5.10_A12` 卸载，`--reload` 卸载重装。
* 模块解到 `/data/local/tmp`，成功或失败都删掉，**不再留 `/data/nh.ko` 这种文件**。

```sh
su -c 'sh nh_loader_safe.sh'            # 装（装过就是 no-op）
su -c 'sh nh_loader_safe.sh --status'   # 看状态
su -c 'sh nh_loader_safe.sh --unload'   # 卸载
su -c 'sh nh_loader_safe.sh --reload'   # 卸载再装
```

### `driver/nh.c`（重写的驱动源码，ABI 完全对得上）

* **不再自摘模块链表 / 不自删 kobject** —— `/proc/modules`、`rmmod`、`insmod`、重启都保持正常。
* **单实例锁**：class 名固定 `nhdrv`。第二次 insert 在 `class_create()` 就会拿到
  `-EEXIST`，干净退出，所有已分配的东西（cdev / chrdev region / class / device）
  按反序释放，不留半注册状态。
* 每个错误分支只回滚自己创建过的东西（不再对没创建的 proc 条目动手）。
* ioctl 数字和结构体跟参考 ko / 你的 `kernel.h` 完全一致：
  * `0x800` init_key → 返回 0（参考 ko 是 -EINVAL，你的 client 只要不因此退出都兼容）
  * `0x801` / `0x802` → `COPY_MEMORY`（32 字节）
  * `0x803` → `MODULE_BASE`（24 字节进、24 字节出，base 写回偏移 16）
  * `0x804..0x809` → **HWBP 真实现**（走内核自带 user hw_breakpoint API，见下）
  * `0x810` / `0x811` → hide/recover：只记账（原因见下），返回 0
  * 兼容 32 位 caller（compat ioctl，结构体按 AAPCS 32 位对齐单独定义）
* 读写走 `access_process_vm()`（跟 `/proc/pid/mem` 同一条路，逐页、`FOLL_FORCE`），
  不用手动页表翻译 + ioremap，少一层崩溃风险。
* 设备名还是 6 位随机 `ABCDEFGNY`，0600 root:root——你 `kernel.h` 里
  `driver_path()` 的扫描条件（6 位、uid/gid 0、size 0、atime==ctime）照旧能认出来。

### 3.1 HWBP（0x804–0x809）——按 `kernel.h` 的结构体 1:1 实现

| cmd | 入参 | 行为 |
|---|---|---|
| `0x804` `HWBP_ADD` | `HW_BP_INFO*` (360B) | 注册/更新一个 user hw breakpoint（同 pid+addr 已存在就重装） |
| `0x806` `HWBP_ENABLE` | `HW_BP_INFO*` | 更新配置并重新挂上（`UpdateAndEnableHwBp`） |
| `0x809` `HWBP_DISABLE` | `HW_BP_INFO*` | 按 pid（+addr）卸掉断点，保留队列 |
| `0x807` `HWBP_CLEAR` | `NULL` | 卸掉全部断点并清空队列 |
| `0x805` `HWBP_GET_HITS` | `HWBP_HIT_ARGS*` | 取命中记录填进 `out_buf`，`real_count` = 条数 |

结构体逐字节对齐（`BUILD_BUG_ON` 在 init 里守着，编译期就会报错）：

```
HW_BP_INFO     360B   HWBP_HIT_ARGS  32B   REGS_INFO  272B   HWBP_HIT_ITEM 296B
32 位版本:     352B                  20B                  288B
```

* `type`：1=R, 2=W, 3=RW, 4=X（X 时 `bp_len` 固定 4）。
* **命中时**：往队列里塞一条 `HWBP_HIT_ITEM`（`task_id` = 线程 pid、
  `hit_addr`、`hit_time` = 单调时钟 ms、`regs_info` = 命中瞬间的
  `x0..x30 / sp / pc / pstate` 快照），**然后**按 `HW_BP_INFO` 里的
  `gp_reg_*` 改寄存器（下标 0–30 = x0–x30，31 = sp，32 = pc，33 = pstate），
  `fp_reg_*` 改 v0–v31（下标 0–31，值用 `fp_reg_values[i][0]=低 64 位 / [1]=高 64 位`）。
  改完返回到用户态就是新值。
* `HWBP_GET_HITS` 是**消费式**的（取走即出队，先入先出）；`pid`/`addr`
  非 0 时按 pid / 地址过滤。队列每断点 64 条、最多 8 个断点。
* fp 寄存器不在 `pt_regs` 里：改的是 4.14 arm64 的
  `current->thread.uw.fpsimd_state.user_fpsimd.vregs[]` 并打
  `TIF_FOREIGN_FPSTATE`，返回用户态时会重新加载。**这条是 best-effort**
  （内核里没有 hook-free 的"先把活着的 fp 寄存器同步存回内存"的办法），
  只改 gp 寄存器最稳。
* 内核侧用的是 `register_user_hw_breakpoint()` / `unregister_hw_breakpoint()`
  （都是 EXPORT_SYMBOL_GPL），**没有任何 inline hook / kprobe / 改 syscall 表**。
  如果编的内核没开 `CONFIG_HAVE_HW_BREAKPOINT` / `CONFIG_PERF_EVENTS`，
  这几个 cmd 自动退回空实现（返回 0、`real_count = 0`），workflow 的
  verify 会打印 `HWBP_SYMBOL_MISSING` 提醒。

### 3.2 hide / recover（0x810 / 0x811）

`kernel.h` 调 `hide_process()` / `recover_process()` 时**不带参数**，所以目标
就是调用方自己的 thread group。在不 hook 的前提下（你要求 hook-free），
把 task 从 pid namespace 里摘出去只能动 `task_struct->tasks` / `struct pid`
的链表 —— 那正是会把内核链表搞坏、导致重启卡死的操作，和这份包的目的相反。
所以这两个 cmd 保持**记账 + 返回 0**（同 `rtdev` 那份的做法），
读写 / 模块基址 / HWBP 都不受影响。

## 4. 构建（4.14.186 的 kernel 源码）

本机没有你的 4.14.186 内核源码，所以源码给你、用 GitHub Actions 出 ko：

1. 把整个 `nh-safe` 目录推到你的 GitHub 仓库；
2. Actions → **Build NH Driver (LKM, 4.14.186)** → Run workflow：
   * `kernel_repo` / `kernel_branch`：你的 4.14.186 内核源码仓库和分支（必填）
   * `defconfig_file`：仓库里放一份你这台机器的 `device.config`（必填，改这个名字也行）
   * `localversion`：默认 `-perf`，要跟 `uname -r` 里的 `-perf-g9be022c0d-dirty` 对上
   * `symvers_url`：有现成 `Module.symvers` 就走快速路径，没有就全量编 modules
3. Workflow 会：Neutron clang 06092026 → 配 defconfig → 编译 → 校验
   **vermagic / module_layout CRC / 未定义符号（必须全部能在 Module.symvers 里解析）/
   hw_breakpoint 导出符号是否存在** → 自动用 `make_loader.sh` 把新编的 `nh.ko`
   打进 `nh_loader_safe.sh` → 作为 artifact 上传。

> 注意：要 insmod 成功，`vermagic` 必须和 `uname -r` **逐字节相同**。
> 你这台的 `4.14.186-perf-g9be022c0d-dirty` 里的 `-g9be022c0d-dirty` 是内核
> 源码 git 状态带出来的，构建仓库必须是同一个 commit（且本地带 `-dirty`
> 得靠 `LOCALVERSION` 或 kernel Makefile 里写死才能精确对上）。Workflow 的
> verify 步骤会直接把算出来的 vermagic 打出来，对不上就改 `localversion`。

## 5. 文件清单

```
nh-safe/
├── nh_loader_safe.sh              ← 修好的 loader（里面嵌的就是你发来的那个 ko，直接刷）
├── nh_loader.template.sh          ← loader 模板（make_loader.sh 用）
├── make_loader.sh                 ← 重新打包 loader 的脚本
├── driver/
│   ├── nh.c                       ← 修好的驱动源码
│   ├── nh.ko                      ← 你发来的参考 ko（原样，仅作参考/对比）
│   └── Makefile
├── .github/workflows/build-nh.yml ← 4.14.186 编译 + 校验 + 自动打包 loader
└── README.md
```

## 6. 万一已经卡在双刷里了

* 双刷之后如果手机还进得去系统：`su -c 'sh nh_loader_safe.sh --unload'` 卸掉即可，
  或者直接重启（这个 ko 不持久化，重启就没了）。
* 如果脚本被放进开机自启导致重启循环：开机进 recovery/TWRP 的 adb shell，删掉
  那个自启脚本（`/data/adb/service.d/` 或 `post-fs-data.d/` 下），再开机。
* 之后换成 `nh_loader_safe.sh`，它是幂等的，放自启里也只会装一次，不会再 reboot。
