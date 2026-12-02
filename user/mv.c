// PA5 Task 2: User-space mv command.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  // Require exactly two path arguments.
  if (argc != 3) {
    fprintf(2, "Usage: mv old new\n");
    exit(1);
  }

  // Invoke the atomic rename system call.
  if (rename(argv[1], argv[2]) < 0) {
    fprintf(2, "mv: cannot rename %s to %s\n",
            argv[1], argv[2]);
    exit(1);
  }

  exit(0);
}
