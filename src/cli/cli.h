#ifndef RIME_CLI_CLI_H
#define RIME_CLI_CLI_H

#include <stdio.h>

#define RIME_VERSION_STR	"0.1.0"

int rime_cli_run(int argc, char **argv, FILE *out, FILE *err);
int rime_cli_main(int argc, char **argv);

#endif /* RIME_CLI_CLI_H */
