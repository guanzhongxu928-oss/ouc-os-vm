#include "kernel/types.h"
#include "user/user.h"

int global_var = 123;

int main(void)
{
  int local_var = 456;

  printf("\n===OUC===c1: address analysis ===\n");
  
    // ... 前面的代码不变 ...
  uint64 stack_addr = (uint64)&local_var;

  // 将变量的类型从 uint64 改为 uint (或者 int)
  uint offset = stack_addr & 0xFFF; // offset 也可以改成 uint
  uint vpn0 = (stack_addr >> 12) & 0x1FF;
  uint vpn1 = (stack_addr >> 21) & 0x1FF;
  uint vpn2 = (stack_addr >> 30) & 0x1FF;

  // ... 打印部分保持不变 ...
  printf("VPN[2]        : %d\n", vpn2);
  printf("VPN[1]        : %d\n", vpn1);
  printf("VPN[0]        : %d\n", vpn0);
  printf("offset        : 0x%x\n", offset); 
  // 注意：如果 offset 改成了 uint，这里 printf 的 %lx 也要改回 %x

  printf("\n===OUC===c1: address analysis Done ===\n");

  // calling vmprint() to print the current process's page table
  printf("\n===OUC===c1: vmprint() ===\n");
  if(vmprint() < 0){
    printf("vmprint failed\n");
    exit(1);
  }
  printf("\n===OUC===c1: vmprint() Done ===\n");

  exit(0);
}