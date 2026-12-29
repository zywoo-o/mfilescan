#include "common.h"

#define BUFSZ 4096
#define BUF_SLOTS 4          /* 每个子进程内部的任务缓冲区：4 个槽位 */

static int g_res_qid;        /* 结果队列 id，子进程里所有线程共用 */

/* 环形缓冲区，受互斥锁和条件变量保护 */
static char g_buf[BUF_SLOTS][PATH_LEN];
static int g_in = 0;
static int g_out = 0;
static int g_count = 0;
static int g_stop = 0;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_not_full  = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_not_empty = PTHREAD_COND_INITIALIZER;

/*
 * 统计一个文件的 行数 / 词数 / 字节数，口径和 wc 一致：
 *   行数 = '\n' 的个数
 *   词数 = 被空白字符分隔开的连续字符段个数
 *   字节数 = read 读到的字节总数
 */
static int count_file(const char *path, long *lines, long *words, long *bytes)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }

    char buf[BUFSZ];
    ssize_t n;
    long l = 0, w = 0, b = 0;
    int in_word = 0;

    while ((n = read(fd, buf, BUFSZ)) > 0) {
        b += n;
        for (ssize_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c == '\n') {
                l++;
            }
            if (isspace(c)) {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                w++;
            }
        }
    }
    close(fd);

    if (n < 0) {
        return 0;
    }

    *lines = l;
    *words = w;
    *bytes = b;
    return 1;
}

/* 工作线程：从缓冲区里取文件路径，统计完把结果发回父进程 */
static void *worker_thread(void *arg)
{
    long id = (long)arg;
    long tid = (long)syscall(SYS_gettid);

    printf("  [子进程 pid=%ld] 线程 %ld 开工 (tid=%ld)\n",
           (long)getpid(), id, tid);

    for (;;) {
        char path[PATH_LEN];

        pthread_mutex_lock(&g_lock);
        while (g_count == 0 && !g_stop) {
            pthread_cond_wait(&g_not_empty, &g_lock);
        }
        if (g_count == 0 && g_stop) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        snprintf(path, sizeof(path), "%s", g_buf[g_out]);
        g_out = (g_out + 1) % BUF_SLOTS;
        g_count--;
        pthread_cond_signal(&g_not_full);
        pthread_mutex_unlock(&g_lock);

        struct result_msg r;
        memset(&r, 0, sizeof(r));
        r.mtype = MTYPE_RESULT;
        snprintf(r.path, sizeof(r.path), "%s", path);
        r.pid = (long)getpid();
        r.tid = tid;
        r.ok = count_file(path, &r.lines, &r.words, &r.bytes);

        if (msgsnd(g_res_qid, &r, sizeof(r) - sizeof(long), 0) < 0) {
            perror("msgsnd(result)");
        }
        usleep(15000);   /* 模拟处理耗时，让同一子进程里的多个线程都能分到任务 */
    }

    printf("  [子进程 pid=%ld] 线程 %ld 收工\n", (long)getpid(), id);
    return NULL;
}

void worker_process(int task_qid, int res_qid, int nthreads)
{
    g_res_qid = res_qid;

    pthread_t tids[16];
    if (nthreads > 16) {
        nthreads = 16;
    }

    int created = 0;
    for (long i = 0; i < nthreads; i++) {
        if (pthread_create(&tids[i], NULL, worker_thread, (void *)(i + 1)) != 0) {
            fprintf(stderr, "子进程 %ld: pthread_create 失败\n", (long)getpid());
            break;
        }
        created++;
    }
    printf("子进程 pid=%ld 就绪，共 %d 个工作线程\n", (long)getpid(), created);

    /*
     * 子进程的主线程充当「生产者」：从任务队列取文件路径，放进本地缓冲区。
     * 收到 MTYPE_STOP 后通知所有工作线程收工。
     */
    struct task_msg t;
    for (;;) {
        if (msgrcv(task_qid, &t, sizeof(t.path), 0, 0) < 0) {
            perror("msgrcv(task)");
            break;
        }
        if (t.mtype == MTYPE_STOP) {
            break;
        }

        pthread_mutex_lock(&g_lock);
        while (g_count == BUF_SLOTS) {
            pthread_cond_wait(&g_not_full, &g_lock);
        }
        snprintf(g_buf[g_in], PATH_LEN, "%s", t.path);
        g_in = (g_in + 1) % BUF_SLOTS;
        g_count++;
        pthread_cond_signal(&g_not_empty);
        pthread_mutex_unlock(&g_lock);
        usleep(15000);   /* 放慢领取节奏，让多个子进程都有机会领到任务 */
    }

    /* 通知所有工作线程：没有新任务了，把缓冲区里剩下的做完就退出 */
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    pthread_cond_broadcast(&g_not_empty);
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < created; i++) {
        pthread_join(tids[i], NULL);
    }
    printf("子进程 pid=%ld 全部线程已收工，退出\n", (long)getpid());
}
