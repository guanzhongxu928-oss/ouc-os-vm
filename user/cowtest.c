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

#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

#define PGSIZE 4096

// 与 kernel/memlayout.h 中的 USYSCALL 保持一致；若课程调整了地址，请同步修改
#define USYSCALL_ADDR 0x3fffffd000UL

static int  t_failed;
static char t_reason[128];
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

  p = sbrk(256 * PGSIZE);                       // 1 MB，仅访问少数页
  if(p == (char*)-1){
    fail("sbrk 失败");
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

static struct {
  const char *name;
  void (*fn)(void);
} tests[] = {
  { "basic isolation",     test_basic },
  { "multi-child sharing", test_multi_child },
  { "kernel copyout",      test_copyout },
  { "usyscall read-only",  test_usyscall_ro },
  { "lazy + cow",          test_lazy_cow },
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
