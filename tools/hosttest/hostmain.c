/*
 * hostmain.c - 开发机侧 st++ 驱动：把 argv 交给编译器核心
 */
#include "stpp_host.h"

int main(int argc, char** argv)
{
    /* OS 侧 cmd_argv(0) 就是第一个参数（命令行里不含程序名），
       主机侧 argv[0] 是程序本身，这里对齐语义。 */
    host_set_args(argc - 1, argv + 1);
    return stpp_main();
}
