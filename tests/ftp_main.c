/* Host harness for switch/source/ftp.c: serves ./sdmc: on the given port. */
#include "../switch/source/ftp.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: ftp_main PORT PASSWORD\n"); return 2; }
    /* the console never raises SIGPIPE on a dropped client; Linux would kill us */
    signal(SIGPIPE, SIG_IGN);
    if (ftp_start((uint16_t)atoi(argv[1]), argv[2]) != 0) { perror("ftp_start"); return 1; }
    for (;;) pause();
}
