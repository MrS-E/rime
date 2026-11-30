#include "core/scope.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	int ret = 0;
	struct rime_paths paths;

	if (argc > 1 && strcmp(argv[1], "--version") == 0) {
		printf("rime 0.1.0\n");
		goto out;
	}

	if (rime_paths_init(&paths, RIME_SCOPE_USER) < 0) {
		fprintf(stderr, "rime: failed to resolve user scope paths\n");
		ret = 1;
		goto out;
	}

	printf("rime 0.1.0 (user prefix: %s)\n", paths.prefix);
out:
	return ret;
}
