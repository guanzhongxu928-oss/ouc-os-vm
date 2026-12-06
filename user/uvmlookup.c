// user/uvmlookup.c
#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

// 辅助函数：将 16 进制字符串转为 64 位无符号整数
uint64
hex_to_uint64(char *s)
{
  uint64 res = 0;
  // 跳过 "0x" 或 "0X"
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s += 2;
  }
  while (*s) {
    char c = *s;
    if (c >= '0' && c <= '9') {
      res = res * 16 + (c - '0');
    } else if (c >= 'a' && c <= 'f') {
      res = res * 16 + (c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      res = res * 16 + (c - 'A' + 10);
    } else {
      break; // 非法字符直接停止
    }
    s++;
  }
  return res;
}

int
main(int argc, char *argv[])
{
  if (argc != 2) {
    fprintf(2, "Usage: uvmlookup <virtual_address>\n");
    exit(1);
  }

  // 将命令行输入的字符串转为数字
  uint64 va = hex_to_uint64(argv[1]);

  // 发起系统调用查物理地址
  uint64 pa = uvmlookup(va);

  // 打印结果
  if (pa == 0) {
    printf("VA 0x%p is not mapped.\n", (void*)va);
  } else {
    printf("VA 0x%p -> PA 0x%p\n", (void*)va, (void*)pa);
  }

  exit(0);
}