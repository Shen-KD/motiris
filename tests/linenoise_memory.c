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
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../deps/linenoise/linenoise.c"

static void assert_invalid_scalar(const char *s, size_t remaining) {
    size_t len = 0;
    uint32_t cp = utf8DecodeChar(s,remaining,&len);
    assert(len == 1);
    assert(cp == (unsigned char)s[0]);
}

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

    /* Structurally valid continuation bytes do not make these scalars valid. */
    const char overlong2[] = { (char)0xc0, (char)0x80 };
    const char overlong3[] = { (char)0xe0, (char)0x80, (char)0x80 };
    const char overlong4[] = { (char)0xf0, (char)0x80, (char)0x80, (char)0x80 };
    const char surrogate[] = { (char)0xed, (char)0xa0, (char)0x80 };
    const char too_large[] = { (char)0xf4, (char)0x90, (char)0x80, (char)0x80 };
    const char invalid_lead[] = { (char)0xf5, (char)0x80, (char)0x80, (char)0x80 };
    assert_invalid_scalar(overlong2,sizeof(overlong2));
    assert_invalid_scalar(overlong3,sizeof(overlong3));
    assert_invalid_scalar(overlong4,sizeof(overlong4));
    assert_invalid_scalar(surrogate,sizeof(surrogate));
    assert_invalid_scalar(too_large,sizeof(too_large));
    assert_invalid_scalar(invalid_lead,sizeof(invalid_lead));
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

static char *exact_truncated(void) {
    /* The only allocated byte beyond the truncated sequence is its NUL. */
    char *buf = malloc(3);
    assert(buf != NULL);
    buf[0] = (char)0xe2;
    buf[1] = (char)0x82;
    buf[2] = 0;
    return buf;
}

static void test_truncated_navigation(void) {
    struct linenoiseState l;
    char *buf = exact_truncated();
    init_state(&l,buf,2);
    l.pos = 2;
    linenoiseEditMoveLeft(&l);
    assert(l.pos == 1);
    linenoiseEditMoveLeft(&l);
    assert(l.pos == 0);
    close(l.ofd);
    free(buf);

    buf = exact_truncated();
    init_state(&l,buf,2);
    linenoiseEditMoveRight(&l);
    assert(l.pos == 1);
    linenoiseEditMoveRight(&l);
    assert(l.pos == 2);
    close(l.ofd);
    free(buf);

    buf = exact_truncated();
    init_state(&l,buf,2);
    l.pos = 2;
    linenoiseEditBackspace(&l);
    assert(l.len == 1 && l.pos == 1);
    assert((unsigned char)buf[0] == 0xe2 && buf[1] == 0);
    linenoiseEditBackspace(&l);
    assert(l.len == 0 && l.pos == 0 && buf[0] == 0);
    close(l.ofd);
    free(buf);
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

/* Run the real incremental editor with bounded stack and time. A small pipe
 * avoids PTY output backpressure while preserving arbitrary input bytes. */
static void run_pipe_case(const char *name, const char *input, size_t input_len,
                          const char *expected, size_t expected_len) {
    int fds[2];
    int status = 0;
    pid_t pid;
    size_t written = 0;
    assert(pipe(fds) == 0);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct rlimit stack_limit = { 128*1024, 128*1024 };
        struct linenoiseState l;
        char *buf = malloc(expected_len+1);
        char *line;
        int ofd;
        int calls = 0;
        close(fds[1]);
        assert(buf != NULL);
        assert(setrlimit(RLIMIT_STACK,&stack_limit) == 0);
        assert(setenv("LINENOISE_ASSUME_TTY","1",1) == 0);
        assert(setenv("LINENOISE_COLS","80",1) == 0);
        ofd = open("/dev/null",O_RDWR);
        assert(ofd >= 0);
        alarm(5);
        if (linenoiseEditStart(&l,fds[0],ofd,buf,expected_len+1,"") == -1)
            _exit(100);
        while ((line = linenoiseEditFeed(&l)) == linenoiseEditMore) {
            if (++calls > (int)input_len+4) _exit(101);
        }
        if (line == NULL) _exit(102);
        if (strlen(line) != expected_len || memcmp(line,expected,expected_len) != 0)
            _exit(103);
        linenoiseFree(line);
        close(fds[0]);
        close(ofd);
        free(buf);
        _exit(0);
    }

    close(fds[0]);
    while (written < input_len) {
        ssize_t n = write(fds[1],input+written,input_len-written);
        assert(n > 0);
        written += (size_t)n;
    }
    close(fds[1]);
    for (int ticks = 0; waitpid(pid,&status,WNOHANG) == 0; ticks++) {
        if (ticks == 60) {
            kill(pid,SIGKILL);
            waitpid(pid,&status,0);
            fprintf(stderr,"%s exceeded its bounded run time\n",name);
            assert(0);
        }
        usleep(100000);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr,"%s failed: wait status=%d\n",name,status);
        assert(0);
    }
}

static void test_utf8_replay(void) {
    enum { LEADS = 2048 };
    char *many = malloc(LEADS+1);
    assert(many != NULL);
    memset(many,0xc2,LEADS);
    many[LEADS] = '\r';
    run_pipe_case("consecutive C2 then Enter",many,sizeof(char)*(LEADS+1),many,LEADS);
    free(many);

    const char invalid_after_continuation[] = { (char)0xe2, (char)0x82, 'A', '\r' };
    const char invalid_expected[] = { (char)0xe2, (char)0x82, 'A' };
    run_pipe_case("E2 82 A",invalid_after_continuation,
                  sizeof(invalid_after_continuation),invalid_expected,
                  sizeof(invalid_expected));

    const char enter_after_continuation[] = { (char)0xe2, (char)0x82, '\r' };
    const char enter_expected[] = { (char)0xe2, (char)0x82 };
    run_pipe_case("E2 82 Enter",enter_after_continuation,
                  sizeof(enter_after_continuation),enter_expected,
                  sizeof(enter_expected));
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
    for (int ticks = 0; waitpid(pid,&status,WNOHANG) == 0; ticks++) {
        char discard[128];
        if (poll(&pfd,1,100) > 0 && (pfd.revents & POLLIN)) {
            ssize_t nread = read(master,discard,sizeof(discard));
            (void)nread;
        }
        if (ticks > 20) {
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
    if (!strcmp(mode,"replay") || !strcmp(mode,"all")) test_utf8_replay();
    if (!strcmp(mode,"decoder") || !strcmp(mode,"all")) test_decoder();
    if (!strcmp(mode,"navigation") || !strcmp(mode,"all")) test_truncated_navigation();
    if (!strcmp(mode,"delete") || !strcmp(mode,"all")) test_delete();
    if (!strcmp(mode,"completion") || !strcmp(mode,"all")) test_completion();
    if (!strcmp(mode,"pty") || !strcmp(mode,"all")) test_pty();
    return 0;
}
