#include <stdint.h>
#include <stdio.h>

int main(void) {
    printf("\n\t\t\t [app3] is running \n");
    volatile uint64_t *oob_ptr = (volatile uint64_t *)0x00000000DEAD0000ULL;
    *oob_ptr = 0xCAFEBABEULL;
    printf("\n\t\t\t [app3] is running \n");

    return 0;
}
