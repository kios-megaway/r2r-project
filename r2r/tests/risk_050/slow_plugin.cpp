// Controlled startup delay only; loaded explicitly by the owned probe node.
#include <unistd.h>
extern "C" __attribute__((constructor)) void delay_startup(){sleep(10);}
