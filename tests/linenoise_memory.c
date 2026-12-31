/* Focused memory-safety regressions for issue #158. */
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../deps/linenoise/linenoise.c"

static void test_decoder(void) {
    char *truncated = malloc(1);
    assert(truncated != NULL);
    truncated[0] = (char)0xe2;
    assert(utf8NextCharLen(truncated,0,1) == 1);
    assert(utf8StrWidth(truncated,1) == 1);
    free(truncated);

    char invalid[] = { (char)0xe2, 'A', 0 };
    size_t len = 0;
    assert(utf8NextCharLen(invalid,0,2) == 1);
    assert(utf8DecodePrev(invalid,2,&len) == 'A');
    assert(len == 1);
}

static void init_state(struct linenoiseState *l, char *buf, size_t len) {
    memset(l,0,sizeof(*l));
    l->ifd = l->ofd = open("/dev/null",O_RDWR);
    assert(l->ofd >= 0);
    l->buf = buf;
    l->buflen = len;
    l->len = len;
    l->prompt = "";
    l->cols = 80;
}

static void test_delete(void) {
    char *buf = malloc(2);
    struct linenoiseState l;
    assert(buf != NULL);
    buf[0] = (char)0xe2;
    buf[1] = 0;
    init_state(&l,buf,1);
    linenoiseEditDelete(&l);
    assert(l.len == 0 && l.pos == 0 && buf[0] == 0);
    close(l.ofd);
    free(buf);
}

static void completion(const char *s, linenoiseCompletions *lc) {
    (void)s;
    linenoiseAddCompletion(lc,"completed");
}

static void test_completion(void) {
    char buf[16] = "";
    struct linenoiseState l;
    init_state(&l,buf,0);
    l.buflen = sizeof(buf)-1;
    completionCallback = completion;
    refreshLineWithCompletion(&l,NULL,REFRESH_ALL);
    completionCallback = NULL;
    close(l.ofd);
}

static void test_pty(void) {
    int master, slave, status;
    pid_t pid;
    struct pollfd pfd;
    assert(openpty(&master,&slave,NULL,NULL,NULL) == 0);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        char *line;
        close(master);
        if (setsid() == -1 || ioctl(slave,TIOCSCTTY,0) == -1) _exit(100);
        if (dup2(slave,STDIN_FILENO) == -1 ||
            dup2(slave,STDOUT_FILENO) == -1 ||
            dup2(slave,STDERR_FILENO) == -1) _exit(100);
        if (slave > STDERR_FILENO) close(slave);
        setenv("TERM","xterm-256color",1);
        line = linenoise("> ");
        if (line == NULL) _exit(101);
        if (strlen(line) != 1 || (unsigned char)line[0] != 0xe2) _exit(102);
        linenoiseFree(line);
        _exit(0);
    }
    close(slave);
    pfd.fd = master;
    pfd.events = POLLIN;
    /* Answer the initial cursor-position query like a terminal emulator. */
    {
        char setup[12];
        size_t got = 0;
        while (got < sizeof(setup)) {
            ssize_t nread;
            assert(poll(&pfd,1,2000) == 1);
            nread = read(master,setup+got,sizeof(setup)-got);
            assert(nread > 0);
            got += (size_t)nread;
        }
        char moved[10];
        assert(memcmp(setup+8,"\x1b[6n",4) == 0);
        assert(write(master,"\x1b[1;1R",6) == 6);
        got = 0;
        while (got < sizeof(moved)) {
            ssize_t nread;
            assert(poll(&pfd,1,2000) == 1);
            nread = read(master,moved+got,sizeof(moved)-got);
            assert(nread > 0);
            got += (size_t)nread;
        }
        assert(memcmp(moved,"\x1b[999C\x1b[6n",10) == 0);
        assert(write(master,"\x1b[1;80R",7) == 7);
    }
    assert(write(master,"\xe2\r",2) == 2);
    while (waitpid(pid,&status,WNOHANG) == 0) {
        char discard[128];
        if (poll(&pfd,1,100) > 0 && (pfd.revents & POLLIN)) {
            ssize_t nread = read(master,discard,sizeof(discard));
            (void)nread;
        }
        static int ticks;
        if (++ticks > 20) {
            kill(pid,SIGKILL);
            waitpid(pid,&status,0);
            close(master);
            fprintf(stderr,"truncated UTF-8 followed by Enter did not finish\n");
            exit(1);
        }
    }
    close(master);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "all";
    if (!strcmp(mode,"decoder") || !strcmp(mode,"all")) test_decoder();
    if (!strcmp(mode,"delete") || !strcmp(mode,"all")) test_delete();
    if (!strcmp(mode,"completion") || !strcmp(mode,"all")) test_completion();
    if (!strcmp(mode,"pty") || !strcmp(mode,"all")) test_pty();
    return 0;
}
