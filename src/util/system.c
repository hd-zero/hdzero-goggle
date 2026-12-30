#include "system.h"

#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log/log.h"
#include "util/filesystem.h"

int system_exec(const char *command) {
    LOGI("System Execute: %s", command);
    return system(command);
}

int system_script(const char *command) {
    LOGI("System Script: %s", command);

    // basename may edit argument
    const char *script = fs_basename(command);

    // Modify command to log std out and error to a temporary file
    char buffer[256];
    snprintf(buffer,
             sizeof(buffer), "%s > /tmp/%s.log 2>&1",
             command,
             script);
    int retval = system(buffer);

    // Read contents of temporary file and use logging framework
    snprintf(buffer, sizeof(buffer), "/tmp/%s.log", script);
    FILE *fp = fopen(buffer, "r");
    if (fp) {
        char *line = NULL;
        size_t len = 0;
        ssize_t read = 0;
        while ((read = getline(&line, &len, fp)) != -1) {
            line[strcspn(line, "\r\n")] = 0;
            LOGD("%s", line);
        }
        if (line) {
            free(line);
        }
        fclose(fp);
    }

    return retval;
}

void system_output_to(const char *path) {
    int fd = open(path, O_WRONLY | O_APPEND);

    if (fd < 0)
        return;
    if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
        LOGW("output stays where it was, not in %s", path);
    if (fd > STDERR_FILENO)
        close(fd);
}

bool system_output_leave(const char *folder) {
    struct stat output, dir;

    // the same file system? (also when the file has been deleted since)
    if (fstat(STDOUT_FILENO, &output) != 0 || !S_ISREG(output.st_mode) ||
        stat(folder, &dir) != 0 || output.st_dev != dir.st_dev)
        return false;
    system_output_to("/dev/null");
    return true;
}
