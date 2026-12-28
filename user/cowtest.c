// user/cowtest.c
//
// 操作系统Ⅰ · 实验 C3：写时复制（Copy-on-Write）测试程序
//
// 用法：
//   $ cowtest
//
// 退出码：0 = 全部通过，1 = 存在失败用例
//
// 用例说明（与实验指导书 2.9 与附录 B 对应）：
//   [1] basic isolation      fork 后父子互不影响
//   [2] multi-child sharing  三个子进程共享同一批页，引用计数正确
//   [3] kernel copyout       内核通过 copyout 写 COW 页时先复制
//   [4] usyscall read-only   对只读页（USYSCALL）的写必须被杀死，不能被当成 COW
//   [5] lazy + cow           C2 的 lazy 空洞与 C3 的 COW 共存
//   [6] fork must not copy   fork 只共享不复制：唯一能区分“真 COW”与“整页复制”的用例
//
// 关于 [6]：
//   [1]–[5] 检验的是“引入 COW 之后语义是否仍然正确”，用普通 fork 也会全部 PASS，
//   因此它们证明不了“真的实现了 COW”。[6] 换一个角度：先用 sbrk 占住约 80 MB
//   物理内存（逐页写实），再 fork。此时空闲内存已不足 80 MB——
//     · 若 uvmcopy() 仍逐页 kalloc + memmove，第二次复制必然失败，fork 返回 -1；
//     · 只有父子共享同一批物理页（COW），fork 才可能成功。
//   所以 [6] 在未实现 COW 的基线上一定 FAIL，在正确的 COW 上必然 PASS。
//
//   该用例假设 kernel/memlayout.h 中 PHYSTOP 为默认的 128 MB（qemu -m 128M）。
//   若把 PHYSTOP 调大到 160 MB 以上，普通 fork 也能复制成功，
//   [6] 会失去区分能力——此时请同步调大下面的 BIG_PAGES。

#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

#define PGSIZE 4096

// 与 kernel/memlayout.h 中的 USYSCALL 保持一致；若课程调整了地址，请同步修改
#define USYSCALL_ADDR 0x3fffffd000UL

// [6] 占用的物理内存：80 MB（128 MB 机器的约 63%）
#define BIG_PAGES (80 * 1024 / 4)

static int  t_failed;
static char t_reason[160];
static int  nfail;

static void
fail(const char *msg)
{
  if(!t_failed)
    strcpy(t_reason, msg);
  t_failed = 1;
}

// ---------------------------------------------------------------------------
// [1] fork 之后父子进程的数据隔离
// ---------------------------------------------------------------------------
static void
test_basic(void)
{
  char *p;
  int pid, st = 0;

  p = sbrk(2 * PGSIZE);
  if(p == (char*)-1){
    fail("sbrk 失败");
    return;
  }
  memset(p, 'A', 2 * PGSIZE);

  pid = fork();
  if(pid < 0){
    fail("fork 失败");
    return;
  }
  if(pid == 0){
    p[0] = 'B';
    p[PGSIZE] = 'C';
    if(p[0] != 'B' || p[PGSIZE] != 'C')
      exit(1);
    exit(0);
  }

  wait(&st);
  if(st != 0){
    fail("子进程写后读回的数据不对");
    return;
  }
  if(p[0] != 'A' || p[PGSIZE] != 'A'){
    fail("父子进程数据串了（父进程看到了子进程的写入）");
    return;
  }

  p[0] = 'D';
  if(p[0] != 'D'){
    fail("父进程写自己的页失败");
    return;
  }
}

// ---------------------------------------------------------------------------
// [2] 多个子进程共享同一批页：引用计数与释放
// ---------------------------------------------------------------------------
static void
test_multi_child(void)
{
  char *p;
  int i, st, bad = 0;

  p = sbrk(4 * PGSIZE);
  if(p == (char*)-1){
    fail("sbrk 失败");
    return;
  }
  memset(p, 0x11, 4 * PGSIZE);

  for(i = 0; i < 3; i++){
    int pid = fork();
    if(pid < 0){
      fail("fork 失败");
      return;
    }
    if(pid == 0){
      p[i * PGSIZE] = 0x20 + i;                 // 只写自己那一页
      if(p[i * PGSIZE] != 0x20 + i)
        exit(1);
      if(p[3 * PGSIZE] != 0x11)                 // 其它页应仍是父进程写入的值
        exit(2);
      exit(0);
    }
  }

  for(i = 0; i < 3; i++){
    st = 0;
    wait(&st);
    if(st != 0)
      bad = 1;
  }
  for(i = 0; i < 4 * PGSIZE; i++){
    if(p[i] != 0x11){
      bad = 1;
      break;
    }
  }
  if(bad)
    fail("多子进程共享出现数据串或子进程退出异常");
}

// ---------------------------------------------------------------------------
// [3] 内核 copyout 写 COW 页
//     子进程写入 pipe，父进程 read() 到与子进程共享的缓冲区；
//     若 copyout 不先复制，内核会直接改写共享物理页，子进程随后读到 "hello"。
//     父子之间用第二个管道做同步，不依赖 sleep()。
// ---------------------------------------------------------------------------
static void
test_copyout(void)
{
  int fds[2], sync[2], pid, st = 0;
  char *buf, c;

  buf = sbrk(PGSIZE);
  if(buf == (char*)-1){
    fail("sbrk 失败");
    return;
  }
  memset(buf, 'P', PGSIZE);

  if(pipe(fds) < 0 || pipe(sync) < 0){
    fail("pipe 失败");
    return;
  }

  pid = fork();
  if(pid < 0){
    fail("fork 失败");
    return;
  }
  if(pid == 0){
    close(fds[0]);
    close(sync[1]);

    if(write(fds[1], "hello", 5) != 5)
      exit(2);
    close(fds[1]);

    if(read(sync[0], &c, 1) != 1)       // 等父进程完成 read
      exit(3);
    close(sync[0]);

    for(int i = 0; i < 5; i++){
      if(buf[i] != 'P')
        exit(1);                        // 自己的副本被内核写坏了
    }
    exit(0);
  }

  close(fds[1]);
  close(sync[0]);

  if(read(fds[0], buf, 5) != 5)
    fail("read 失败");
  close(fds[0]);

  c = 'x';
  if(write(sync[1], &c, 1) != 1)
    fail("同步写失败");
  close(sync[1]);

  wait(&st);
  if(st != 0){
    fail("copyout 直接改写了共享页（子进程看到了父进程读入的数据）");
    return;
  }
  if(memcmp(buf, "hello", 5) != 0)
    fail("read 读到的数据不正确");
}

// ---------------------------------------------------------------------------
// [4] 真正的只读页（USYSCALL）不能被当成 COW 页复制
// ---------------------------------------------------------------------------
static void
test_usyscall_ro(void)
{
  int pid, st = 0;

  pid = fork();
  if(pid < 0){
    fail("fork 失败");
    return;
  }
  if(pid == 0){
    volatile char *p = (volatile char *)USYSCALL_ADDR;
    *p = 1;                                     // 只读页：应触发缺页并杀死本进程
    exit(0);
  }

  wait(&st);
  if(st == 0)
    fail("写 USYSCALL 页没有被杀死（只读页被当成 COW 复制了）");
}

// ---------------------------------------------------------------------------
// [5] C2 的 lazy 空洞与 C3 的 COW 共存
// ---------------------------------------------------------------------------
static void
test_lazy_cow(void)
{
  char *p;
  int pid, st = 0;

  p = sbrklazy(256 * PGSIZE);                   // 1 MB，仅访问少数页
  if(p == (char*)-1){                     
    fail("sbrklazy 失败");
    return;
  }

  p[0] = 'L';                                   // 只碰第一页，其余保持未映射

  pid = fork();
  if(pid < 0){
    fail("fork 失败");
    return;
  }
  if(pid == 0){
    p[10 * PGSIZE] = 'K';
    p[200 * PGSIZE] = 'M';
    if(p[0] != 'L' || p[10 * PGSIZE] != 'K' || p[200 * PGSIZE] != 'M')
      exit(1);
    exit(0);
  }

  wait(&st);
  if(st != 0){
    fail("子进程访问 lazy 页失败（uvmcopy 未跳过未映射页）");
    return;
  }
  if(p[0] != 'L')
    fail("父进程的第一页被子进程改写");

  p[100 * PGSIZE] = 'Z';                        // 父进程触发自己的 lazy 缺页
  if(p[100 * PGSIZE] != 'Z')
    fail("父进程写 lazy 页失败");
}

// ---------------------------------------------------------------------------
// [6] fork 只共享、不复制：真 COW 的判定
//
//     把大内存实验放进一个子进程，子进程退出时其地址空间会整体归还，
//     不会影响前面用例的统计，也不会把内存留给后面的用例。
//
//     子进程的返回码：
//       0   全部正常
//       11  sbrk 失败（C2 基线未就绪）
//       13  孙进程 fork 失败 —— 说明仍然整页复制，内存不够
//       14  孙进程写 COW 页后读回不一致
//       15  孙进程异常退出
//       16  父副本被孙进程改写（没有写时复制）
// ---------------------------------------------------------------------------
static void
test_fork_sharing(void)
{
  char *p;
  int pid, cpid, st = 0;

  pid = fork();
  if(pid < 0){
    fail("fork 失败");
    return;
  }
  if(pid == 0){
    p = sbrk(BIG_PAGES * PGSIZE);
    if(p == (char*)-1)
      exit(11);

    for(int i = 0; i < BIG_PAGES; i++)
      p[i * PGSIZE] = 0x5a;                     // 逐页写实，占住 80 MB

    cpid = fork();                              // 此时空闲内存已不足 80 MB
    if(cpid < 0)
      exit(13);                                 // 仍整页复制 → 必然失败
    if(cpid == 0){
      p[0] = 0x11;                              // 写共享页：必须触发 COW
      exit(p[0] == 0x11 ? 0 : 14);
    }

    st = 0;
    wait(&st);
    if(st != 0)
      exit(15);
    exit(p[0] == 0x5a ? 0 : 16);                // 父副本不能被孙进程改写
  }

  wait(&st);
  if(st == 0)
    return;

  switch(st){
  case 11:
    fail("sbrk 失败：80MB 地址空间建不起来（C2 基线有问题？）");
    break;
  case 13:
    fail("fork 失败：80MB 仍被整页复制，COW 未生效");
    break;
  case 14:
    fail("子进程写 COW 页后读回不一致");
    break;
  case 15:
    fail("孙进程写 COW 页失败");
    break;
  case 16:
    fail("子进程写入污染了父进程（没有写时复制）");
    break;
  default:
    fail("子进程异常退出（可能内存不足）");
    break;
  }
}

// ---------------------------------------------------------------------------

static struct {
  const char *name;
  void (*fn)(void);
} tests[] = {
  { "basic isolation",     test_basic },
  { "multi-child sharing", test_multi_child },
  { "kernel copyout",      test_copyout },
  { "usyscall read-only",  test_usyscall_ro },
  { "lazy + cow",          test_lazy_cow },
  { "fork must not copy",  test_fork_sharing },
};

int
main(void)
{
  int i, n;

  n = sizeof(tests) / sizeof(tests[0]);

  printf("===OUC===c3: cow test ===\n");
  for(i = 0; i < n; i++){
    t_failed = 0;
    t_reason[0] = 0;

    printf("[%d] %s", i + 1, tests[i].name);
    for(int k = strlen(tests[i].name) + 4; k < 26; k++)
      printf(".");

    tests[i].fn();

    if(t_failed){
      printf("   FAIL\n");
      printf("    %s\n", t_reason);
      nfail++;
    } else {
      printf(" PASS\n");
    }
  }
  printf("=== c3 cow test finished ===\n");

  exit(nfail ? 1 : 0);
}
