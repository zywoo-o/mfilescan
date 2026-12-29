#ifndef MFILESCAN_COMMON_H
#define MFILESCAN_COMMON_H

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PATH_LEN 512

/* 消息队列里的消息类型：类型由我们自己的程序约定 */
#define MTYPE_TASK   1    /* 父进程 -> 子进程：一个待统计的文件 */
#define MTYPE_RESULT 2    /* 子进程 -> 父进程：一个文件的统计结果 */
#define MTYPE_STOP   99   /* 父进程 -> 子进程：收工 */

struct task_msg {
    long mtype;
    char path[PATH_LEN];
};

struct result_msg {
    long mtype;
    char path[PATH_LEN];
    long lines;
    long words;
    long bytes;
    long pid;             /* 哪个子进程算的 */
    long tid;             /* 哪个线程算的 */
    int  ok;              /* 1 = 成功，0 = 打开或读取失败 */
};

/* 在 worker.c 中实现：子进程里的工作流程 */
void worker_process(int task_qid, int res_qid, int nthreads);

#endif
