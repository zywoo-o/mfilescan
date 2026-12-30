# mfilescan —— 多进程 + 多线程的目录文件统计工具

《UNIX 操作系统（APUE）》课程成果（自选题目）。GitHub 仓库：<https://github.com/zywoo-o/mfilescan>。
程序递归扫描一个目录，把每个文件当作一个任务，
用 **多个子进程 + 每个子进程多个工作线程** 并行统计每个文件的行数、词数、字节数，
最后汇总输出并写入 `report.txt`。统计口径与系统命令 `wc -l -w -c` 一致。

## 功能

- 递归扫描指定目录，只统计普通文件（可进入子目录）
- 父进程 `fork` 出 N 个子进程（多进程）
- 每个子进程内 `pthread_create` 出 M 个工作线程（多线程）
- 子进程内用 **互斥锁 + 条件变量** 实现 4 槽位的任务缓冲区（生产者-消费者）
- 父进程与子进程通过 System V 消息队列派发任务、回传结果（课程实验三内容）
- 汇总结果写入 `report.txt`，结束时自动删除消息队列，不留 IPC 垃圾
- 打印每条结果由哪个子进程（pid）、哪个线程（tid）完成

## 目录结构

```
mfilescan/
├── Makefile
├── README.md
├── src/
│   ├── common.h      # 公共头文件：消息结构体、消息类型常量
│   ├── main.c        # 父进程：扫描目录、fork、派发任务、汇总写报告
│   └── worker.c      # 子进程：创建线程、环形缓冲区、互斥锁/条件变量、统计文件
├── testdata/         # 演示用测试目录（含子目录、空文件、超过 4KB 的大文件）
└── docs/
    ├── mfilescan_讲解PPT.pptx   # 讲解 PPT（共 10 页，含每页演讲备注）
    ├── mfilescan_讲解视频.mp4   # 最终讲解视频（8 分 00 秒，本人录音对齐 PPT 合成，随作业提交）
    ├── 功能点实施情况.xlsx       # 评分特征对照表 + 验证记录（含实际视频时间点）
    ├── 讲解文稿.md / .docx       # 讲解逐页文稿（照着读版）
    ├── 录屏脚本.md              # 最终视频时间轴与提交对照
    └── wandbox_demo.c           # 单文件在线演示版（Wandbox 用，自动生成 testdata）
```

## 编译

```bash
make
```

或者不用 Makefile 直接编译：

```bash
gcc -Wall -O2 -pthread -o mfilescan src/main.c src/worker.c
```

## 运行

```bash
./mfilescan testdata 2 2
```

参数含义：`./mfilescan [目录] [子进程数] [每个子进程的线程数]`

- 目录省略时为当前目录 `.`
- 子进程数默认 2（范围 1-16），线程数默认 2（范围 1-8）
- 建议在项目根目录下运行（消息队列的 key 由 `ftok(".", ...)` 根据当前目录计算）

运行结束后会生成 `report.txt`。

## 验证结果是否正确

```bash
find testdata -type f | sort | xargs wc -l -w -c
```

本次 `testdata` 共 8 个文件，两种方式合计都是：

```
143 行   1370 词   6923 字节
```

（每个文件的行列顺序可能不同，因为多个线程谁先算完谁先回结果；合计对得上即可。）

### 实际验证记录

- 编译：`gcc -Wall -O2 -pthread -o mfilescan src/main.c src/worker.c` → 零警告、零错误
- 运行：`./mfilescan testdata 2 2` → 子进程 pid=3、4 与线程 tid=5、6、7、8 均参与统计
- 结果：`共统计 8 个文件：143 行 1370 词 6923 字节`，与 `wc -l -w -c` 合计一致
- 收尾：`ipcs -q` 无残留队列，`report.txt` 已生成
- 详细输出见 `docs/功能点实施情况.xlsx` 的“验证记录”工作表

### 没有本地 Linux 环境时如何在线演示

`docs/wandbox_demo.c` 是把三个源文件合并成的单文件演示版（自动创建 testdata 后运行）。
打开 <https://wandbox.org/>，编译器选 `gcc-head-c`，Compiler options 填 `-Wall -O2 -pthread`，
粘贴该文件内容后点 Run 即可得到与上面相同的输出。

## 工作原理

```
                System V 消息队列（任务）        System V 消息队列（结果）
  ┌──────────┐   MTYPE_TASK=1  ┌──────────┐   MTYPE_RESULT=2  ┌──────────┐
  │  父进程   │ ──────────────▶ │  子进程1  │ ────────────────▶ │  父进程   │
  │ scan_dir │                 │ 主线程    │                   │ collect  │
  │ fork N   │                 │  │ push   │                   │ 汇总     │
  │          │                 │  ▼        │                   │ report.txt│
  │          │                 │ 环形缓冲区 │                   └──────────┘
  │          │                 │ (mutex +  │
  │          │                 │  cond)    │
  │          │                 │  ▲ pop    │
  │          │                 │ 工作线程×M │
  └──────────┘                 └──────────┘
```

1. 父进程递归扫描目录，得到待统计文件列表。
2. 父进程创建两个消息队列，然后 `fork` 出 N 个子进程。
3. 每个子进程再创建 M 个工作线程；子进程主线程从任务队列取路径，放进本地 4 槽环形缓冲区；
   工作线程从缓冲区取路径，用 `open` / `read` 统计行、词、字节，通过结果队列发回父进程。
4. 父进程发完所有任务后，给每个子进程发一条 `MTYPE_STOP` 收工消息；
   子进程收到后把缓冲区剩余任务做完再退出。
5. 父进程逐条接收结果、累加、写 `report.txt`，最后 `waitpid` 回收子进程并删除两个队列。

### 关键同步点

- **互斥锁 `g_lock`**：保护环形缓冲区的 `g_buf / g_in / g_out / g_count`
- **条件变量 `g_not_empty`**：缓冲区为空时工作线程睡眠等待；有任务放入时 `signal` 唤醒；
  收工时 `broadcast` 唤醒全部线程
- **条件变量 `g_not_full`**：缓冲区满时生产者等待；工作线程取走一个后 `signal` 唤醒
- 等待条件用 `while` 而不是 `if`，防止被唤醒后条件又被别人改掉

## 评分特征对应（自评用）

| 序号 | 知识点 | 实现位置 |
|---|---|---|
| 1 | UNIX 下可编译运行 | `make` 或 `gcc -Wall -O2 -pthread -o mfilescan src/main.c src/worker.c` |
| 2 | 多线程 | `src/worker.c` 的 `worker_process()` 中 `pthread_create` 创建 M 个工作线程 |
| 3 | 多进程 | `src/main.c` 的 `fork()` 循环创建 N 个子进程，`waitpid` 回收 |
| 7 | 同步机制：锁 | `src/worker.c` 的 `pthread_mutex_lock / unlock`（`g_lock`） |
| 8 | 同步机制：条件变量 | `src/worker.c` 的 `g_not_full`、`g_not_empty` 与 `pthread_cond_wait / signal / broadcast` |

## 常见问题

- **编译报 `undefined reference to pthread_create`**：链接时没有加 `-pthread`。
- **`ipcs -q` 里还有残留队列**：程序正常结束时会自动删除；如果中途按了 `Ctrl+C`，
  可以手动 `ipcrm -q <msqid>` 删掉，下次运行程序开始时也会自动清理同 key 的旧队列。
- **`ftok: No such file or directory`**：确保当前目录存在且可读。
- **统计总数和 `wc` 差一点**：确认运行期间没有文件被修改；`report.txt` 本身如果被扫进目录，
  两边统计的对象要一致（建议只对 `testdata` 运行）。
