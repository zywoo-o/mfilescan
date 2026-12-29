#include "common.h"

#define DEFAULT_PROCS   2
#define DEFAULT_THREADS 2
#define MAX_WORKERS     16

struct file_list {
    char **paths;
    size_t count;
    size_t cap;
};

struct totals {
    long lines;
    long words;
    long bytes;
    long failed;
};

static void add_file(struct file_list *fl, const char *path)
{
    if (fl->count == fl->cap) {
        size_t newcap = fl->cap ? fl->cap * 2 : 16;
        char **p = realloc(fl->paths, newcap * sizeof(char *));
        if (p == NULL) {
            perror("realloc");
            exit(1);
        }
        fl->paths = p;
        fl->cap = newcap;
    }

    char *copy = malloc(strlen(path) + 1);
    if (copy == NULL) {
        perror("malloc");
        exit(1);
    }
    strcpy(copy, path);
    fl->paths[fl->count++] = copy;
}

/* 递归扫描目录，把所有普通文件的路径收集起来 */
static void scan_dir(const char *dir, struct file_list *fl)
{
    DIR *dp = opendir(dir);
    if (dp == NULL) {
        fprintf(stderr, "opendir %s: %s\n", dir, strerror(errno));
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dp)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char full[PATH_LEN];
        int len = snprintf(full, sizeof(full), "%s/%s", dir, entry->d_name);
        if (len < 0 || len >= (int)sizeof(full)) {
            fprintf(stderr, "路径太长，跳过：%s/%s\n", dir, entry->d_name);
            continue;
        }

        struct stat st;
        if (lstat(full, &st) < 0) {
            perror(full);
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            scan_dir(full, fl);
        } else if (S_ISREG(st.st_mode)) {
            add_file(fl, full);
        }
    }
    closedir(dp);
}

/* 创建队列前先把上次异常退出留下的同名老队列删掉，保证每次运行都是干净的 */
static int create_queue(key_t key)
{
    int old = msgget(key, 0);
    if (old >= 0) {
        msgctl(old, IPC_RMID, NULL);
    }
    return msgget(key, IPC_CREAT | 0666);
}

static void remove_queue(int *qid)
{
    if (*qid >= 0) {
        msgctl(*qid, IPC_RMID, NULL);
        *qid = -1;
    }
}

/*
 * 从结果队列取一条结果。
 * blocking=1：没有结果就阻塞等待；blocking=0：没有结果立刻返回 0。
 * 返回 1 表示收到一条，0 表示非阻塞模式下暂时没有，-1 表示出错。
 */
static int collect_one(int res_qid, int blocking, struct totals *tot, FILE *report)
{
    struct result_msg r;
    int flags = blocking ? 0 : IPC_NOWAIT;

    if (msgrcv(res_qid, &r, sizeof(r) - sizeof(long), MTYPE_RESULT, flags) < 0) {
        if (!blocking && errno == ENOMSG) {
            return 0;
        }
        perror("msgrcv(result)");
        return -1;
    }

    if (r.ok) {
        printf("[结果] 进程 %ld 线程 %ld：%6ld 行 %6ld 词 %7ld 字节  %s\n",
               r.pid, r.tid, r.lines, r.words, r.bytes, r.path);
        tot->lines += r.lines;
        tot->words += r.words;
        tot->bytes += r.bytes;
        if (report != NULL) {
            fprintf(report, "%8ld %8ld %9ld  %s\n",
                    r.lines, r.words, r.bytes, r.path);
        }
    } else {
        printf("[失败] 进程 %ld 线程 %ld：打不开或读取失败  %s\n",
               r.pid, r.tid, r.path);
        tot->failed++;
        if (report != NULL) {
            fprintf(report, "%8s %8s %9s  %s\n", "-", "-", "-", r.path);
        }
    }
    return 1;
}

/*
 * 发消息。任务队列满时先顺手把已经算完的结果收回来，
 * 避免「父进程等任务队列空、子进程等结果队列空」这种互相卡死。
 */
static int send_msg_retry(int qid, const void *msgp, size_t msgsz,
                          int res_qid, struct totals *tot, FILE *report,
                          int *received)
{
    while (msgsnd(qid, msgp, msgsz, IPC_NOWAIT) < 0) {
        if (errno != EAGAIN) {
            perror("msgsnd");
            return -1;
        }
        int got;
        while ((got = collect_one(res_qid, 0, tot, report)) > 0) {
            *received += got;
        }
        if (got < 0) {
            return -1;
        }
        usleep(1000);
    }
    return 0;
}

int main(int argc, char *argv[])
{
    setvbuf(stdout, NULL, _IOLBF, 0);   /* 输出重定向时也按行刷新，子进程日志不丢 */

    const char *dir = ".";
    int nproc = DEFAULT_PROCS;
    int nthreads = DEFAULT_THREADS;

    if (argc >= 2) {
        dir = argv[1];
    }
    if (argc >= 3) {
        nproc = atoi(argv[2]);
    }
    if (argc >= 4) {
        nthreads = atoi(argv[3]);
    }
    if (argc > 4 || nproc < 1 || nproc > MAX_WORKERS || nthreads < 1 || nthreads > 8) {
        fprintf(stderr, "用法: %s [目录] [子进程数 1-%d] [每进程线程数 1-8]\n",
                argv[0], MAX_WORKERS);
        return 1;
    }

    struct file_list files = {0};
    scan_dir(dir, &files);
    printf("扫描目录 %s：共找到 %zu 个普通文件\n", dir, files.count);
    if (files.count == 0) {
        fprintf(stderr, "没有找到可统计的文件\n");
        free(files.paths);
        return 1;
    }

    key_t task_key = ftok(".", 'T');
    key_t res_key  = ftok(".", 'R');
    if (task_key < 0 || res_key < 0) {
        perror("ftok");
        return 1;
    }

    int task_qid = create_queue(task_key);
    int res_qid  = create_queue(res_key);
    if (task_qid < 0 || res_qid < 0) {
        perror("msgget");
        remove_queue(&task_qid);
        remove_queue(&res_qid);
        return 1;
    }
    printf("任务队列 id=%d，结果队列 id=%d\n", task_qid, res_qid);
    printf("启动 %d 个子进程，每个子进程 %d 个工作线程\n", nproc, nthreads);

    /* 多进程：fork 出 nproc 个子进程，每个子进程内部再开多个线程 */
    pid_t kids[MAX_WORKERS];
    int nkids = 0;
    for (int i = 0; i < nproc; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            break;
        }
        if (pid == 0) {
            worker_process(task_qid, res_qid, nthreads);
            _exit(0);
        }
        kids[nkids++] = pid;
    }
    if (nkids == 0) {
        fprintf(stderr, "没有创建出任何子进程\n");
        remove_queue(&task_qid);
        remove_queue(&res_qid);
        return 1;
    }

    FILE *report = fopen("report.txt", "w");
    if (report == NULL) {
        perror("fopen report.txt");
    } else {
        fprintf(report, "%8s %8s %9s  %s\n", "行数", "词数", "字节数", "文件");
    }

    struct totals tot = {0};
    int received = 0;
    int failed = 0;

    /* 把每个文件当成一个任务，依次投递到任务队列 */
    for (size_t i = 0; i < files.count; i++) {
        struct task_msg t;
        memset(&t, 0, sizeof(t));
        t.mtype = MTYPE_TASK;
        snprintf(t.path, sizeof(t.path), "%s", files.paths[i]);
        if (send_msg_retry(task_qid, &t, sizeof(t.path),
                           res_qid, &tot, report, &received) < 0) {
            failed = 1;
            break;
        }
    }

    /* 每个子进程发一条收工消息 */
    if (!failed) {
        for (int i = 0; i < nkids; i++) {
            struct task_msg t;
            memset(&t, 0, sizeof(t));
            t.mtype = MTYPE_STOP;
            if (send_msg_retry(task_qid, &t, sizeof(t.path),
                               res_qid, &tot, report, &received) < 0) {
                failed = 1;
                break;
            }
        }
    }

    /* 每个文件对应一条结果，一共收 files.count 条 */
    if (!failed) {
        while (received < (int)files.count) {
            int got = collect_one(res_qid, 1, &tot, report);
            if (got <= 0) {
                failed = 1;
                break;
            }
            received += got;
        }
    }

    if (failed) {
        /* 出错时子进程可能还阻塞在队列上：先删队列让它们返回，再回收 */
        remove_queue(&task_qid);
        remove_queue(&res_qid);
    }

    for (int i = 0; i < nkids; i++) {
        waitpid(kids[i], NULL, 0);
    }
    remove_queue(&task_qid);
    remove_queue(&res_qid);

    if (failed) {
        fprintf(stderr, "运行过程中出现错误，已清理子进程和消息队列\n");
        if (report != NULL) {
            fclose(report);
        }
        for (size_t i = 0; i < files.count; i++) {
            free(files.paths[i]);
        }
        free(files.paths);
        return 1;
    }

    printf("--------------------------------------------------\n");
    printf("共统计 %zu 个文件：%ld 行  %ld 词  %ld 字节\n",
           files.count, tot.lines, tot.words, tot.bytes);
    if (tot.failed > 0) {
        printf("其中 %ld 个文件打不开或读取失败\n", tot.failed);
    }
    printf("任务队列和结果队列已删除\n");

    if (report != NULL) {
        fprintf(report, "--------------------------------------------------\n");
        fprintf(report, "合计 %zu 个文件：%ld 行  %ld 词  %ld 字节\n",
                files.count, tot.lines, tot.words, tot.bytes);
        fclose(report);
        printf("统计报告已写入 report.txt\n");
    }

    for (size_t i = 0; i < files.count; i++) {
        free(files.paths[i]);
    }
    free(files.paths);
    return 0;
}
