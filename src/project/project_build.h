#ifndef IRON_PROJECT_BUILD_H
#define IRON_PROJECT_BUILD_H

/* Handle project-mode commands: build, run, check, test, fmt.
 * cmd is one of "build", "run", "check", "test", "fmt".
 * Returns exit code. */
int cmd_project(const char *cmd, int argc, char **argv);

/* `iron debug file.iron [--gdb|--lldb] [-- args]`: build the file with
 * --debug into a temporary directory and debug it. */
int iron_debug_file(int argc, char **argv);

/* `iron dap [--adapter <path>]`: the debug adapter editors run (#347).
 * self_path is this iron binary, which the adapter builds with. */
int iron_dap(const char *self_path, int argc, char **argv);

/* `iron debug --check` / `iron dap --check`: report what debugging needs
 * on this machine and how to install what is missing; 0 when ready. */
int iron_debug_check(const char *self_path);

/* `[ml] backend` of the iron.toml above the working directory, as
 * IRON_ML_BACKEND for the ironc processes iron starts, unless the
 * environment already sets it (an explicit --ml-backend is passed on as
 * a flag and wins over both). */
void iron_project_ml_env(void);

#endif /* IRON_PROJECT_BUILD_H */
