/*
 * amigacli_daemon_stream.c
 *
 * Streaming AmigaOS / WinUAE CLI daemon using bsdsocket.library.
 *
 * Protocol:
 *   client -> server:
 *     uint32_be command_length
 *     command bytes
 *
 *   server -> client frames:
 *     uint32_be frame_type
 *     uint32_be payload_length
 *     payload bytes
 *
 *   frame_type 1 = output chunk
 *   frame_type 2 = exit code, payload is int32_be
 *
 * Run from Amiga Shell:
 *
 *   amigacli_daemon_stream 31337 127.0.0.1
 */

#if defined(__VBCC) && !defined(__VBCC__)
#define __VBCC__ 1
#endif

#include <exec/types.h>
#include <exec/memory.h>

#include <dos/dos.h>
#include <dos/dostags.h>
#include <dos/dosextens.h>

#include <utility/tagitem.h>

#include <proto/exec.h>
#include <proto/dos.h>

#if defined(LATTICE) && !defined(__VBCC__)
#include <ss/socket.h>
#include <sys/time.h>
#define SocketBase SockBase
#define CloseSocket(s) s_close(s)
#define WaitSelect(n, r, w, e, t, sigs) selectwait(n, r, w, e, t, (long *)(sigs))
#else
#include <proto/socket.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

#define MAX_CMD       1024
#define CHUNK_SIZE    1024

#define FRAME_OUTPUT  1
#define FRAME_EXIT    2

#define NO_DOS_REQUESTERS ((APTR)-1L)
#define BREAK_SIGNALS (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D | SIGBREAKF_CTRL_E | SIGBREAKF_CTRL_F)
#define WAIT_BREAK    0
#define WAIT_READY    1
#define WAIT_TIMEOUT  2
#define CONSOLE_PREFIX "@console"
#define CONSOLE_WAIT_SECONDS 900
#define ABORT_WAIT_TICKS 250

/*
 * Some AmigaOS 3.x NDK headers leave SYS_Error commented out even though
 * newer DOS supports it. Without this, command templates and errors that
 * write to stderr are not captured by the daemon.
 */
#ifndef SYS_Error
#define SYS_Error (SYS_Dummy + 6)
#endif

#if defined(LATTICE) && !defined(__VBCC__)
struct Library *SockBase = NULL;
#else
struct Library *SocketBase = NULL;
#endif

static int init_socket_runtime(void)
{
#if defined(LATTICE) && !defined(__VBCC__)
    return setup_sockets(8, &errno) != 0;
#else
    return TRUE;
#endif
}

static void cleanup_socket_runtime(void)
{
#if defined(LATTICE) && !defined(__VBCC__)
    cleanup_sockets();
#endif
}

struct RunState {
    char command[MAX_CMD + 1];
    char pipe_name[80];
    char script_name[80];
    char exec_command[96];
    volatile LONG done;
    volatile LONG rc;
};

/*
 * One client/command at a time.
 * Do not make this concurrent without replacing this shared global state.
 */
static struct RunState *g_state = NULL;
static ULONG g_pipe_counter = 0;
static int g_shutdown_requested = FALSE;

static char cmd_buf[MAX_CMD + 1];
static char io_buf[CHUNK_SIZE];
static char status_buf[MAX_CMD + 80];

#ifndef __regargs
#define __regargs
#endif

/*
 * Disable AmigaDOS requesters for the current process.
 *
 * This stops DOS-level popups such as:
 *   "Please insert volume XYZ in any drive"
 *
 * Instead, DOS calls should fail normally and the command should return
 * an error that can be streamed back to the MCP client.
 */
static APTR disable_dos_requesters(void)
{
    struct Process *proc;
    APTR old;

    proc = (struct Process *)FindTask(NULL);
    old = NULL;

    if (proc) {
        old = proc->pr_WindowPtr;
        proc->pr_WindowPtr = NO_DOS_REQUESTERS;
    }

    return old;
}

static void restore_dos_requesters(APTR old)
{
    struct Process *proc;

    proc = (struct Process *)FindTask(NULL);

    if (proc) {
        proc->pr_WindowPtr = old;
    }
}

static int recv_all(LONG sock, char *buf, LONG len)
{
    LONG got;
    LONG n;

    got = 0;

    while (got < len) {
        n = recv(sock, buf + got, len - got, 0);
        if (n <= 0) {
            return FALSE;
        }

        got += n;
    }

    return TRUE;
}

static int send_all(LONG sock, const char *buf, LONG len)
{
    LONG sent;
    LONG n;

    sent = 0;

    while (sent < len) {
        n = send(sock, (char *)buf + sent, len - sent, 0);
        if (n <= 0) {
            return FALSE;
        }

        sent += n;
    }

    return TRUE;
}

static int send_frame(LONG sock, ULONG frame_type, const char *payload, ULONG len)
{
    ULONG net_type;
    ULONG net_len;

    net_type = htonl(frame_type);
    net_len = htonl(len);

    if (!send_all(sock, (char *)&net_type, 4)) {
        return FALSE;
    }

    if (!send_all(sock, (char *)&net_len, 4)) {
        return FALSE;
    }

    if (len > 0 && payload != NULL) {
        if (!send_all(sock, payload, len)) {
            return FALSE;
        }
    }

    return TRUE;
}

static int send_output_text(LONG sock, const char *text)
{
    return send_frame(sock, FRAME_OUTPUT, text, strlen(text));
}

static int send_command_status(LONG sock, const char *prefix, const char *command)
{
    sprintf(status_buf, "[amiga] %s: %s\n", prefix, command);
    PutStr(status_buf);
    return send_output_text(sock, status_buf);
}

static int send_exit_status(LONG sock, LONG rc)
{
    sprintf(status_buf, "[amiga] command finished with return code %ld\n", rc);
    PutStr(status_buf);
    return send_output_text(sock, status_buf);
}

static int send_status_text(LONG sock, const char *text)
{
    PutStr((STRPTR)text);
    return send_output_text(sock, text);
}

static int send_exit_frame(LONG sock, LONG rc)
{
    ULONG net_rc;

    net_rc = htonl((ULONG)rc);

    return send_frame(sock, FRAME_EXIT, (char *)&net_rc, 4);
}

static int client_socket_closed(LONG sock)
{
    fd_set readfds;
    struct timeval timeout;
    char byte;
    LONG ready;
    LONG n;

    memset(&readfds, 0, sizeof(readfds));
    FD_SET(sock, &readfds);

    timeout.tv_sec = 0;
    timeout.tv_usec = 0;

    ready = WaitSelect(sock + 1, &readfds, NULL, NULL, &timeout, NULL);
    if (ready <= 0) {
        return FALSE;
    }

#ifdef MSG_PEEK
    n = recv(sock, &byte, 1, MSG_PEEK);
#else
    n = recv(sock, &byte, 1, 0);
#endif

    return n <= 0;
}

static void signal_process_break(struct Process *proc)
{
    if (proc) {
        Signal((struct Task *)proc, SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D);
    }
}

static void wait_for_runstate_done_or_timeout(struct RunState *st, ULONG ticks)
{
    ULONG waited;

    waited = 0;
    while (!st->done && waited < ticks) {
        Delay(1);
        waited++;
    }
}

static int wait_for_server_socket_or_break(LONG server)
{
    fd_set readfds;
    struct timeval timeout;
    ULONG signals;
    LONG ready;

    if (SetSignal(0L, 0L) & BREAK_SIGNALS) {
        return WAIT_BREAK;
    }

    memset(&readfds, 0, sizeof(readfds));
    FD_SET(server, &readfds);

    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    signals = BREAK_SIGNALS;

    ready = WaitSelect(server + 1, &readfds, NULL, NULL, &timeout, &signals);

    if (signals & BREAK_SIGNALS) {
        return WAIT_BREAK;
    }

    if (ready > 0 && FD_ISSET(server, &readfds)) {
        return WAIT_READY;
    }

    return WAIT_TIMEOUT;
}

static int write_command_script(struct RunState *st)
{
    BPTR script_fh;

    script_fh = Open(st->script_name, MODE_NEWFILE);
    if (!script_fh) {
        return FALSE;
    }

    /*
     * Let multi-line command batches continue after non-zero commands so the
     * caller can do cleanup/listing steps. The process exit code is still the
     * shell's final result.
     */
    FPuts(script_fh, "FailAt 999\n");
    FPuts(script_fh, st->command);
    FPuts(script_fh, "\n");

    Close(script_fh);
    return TRUE;
}

static const char *skip_console_prefix(const char *command)
{
    const char *body;

    if (strncmp(command, CONSOLE_PREFIX, strlen(CONSOLE_PREFIX)) != 0) {
        return NULL;
    }

    body = command + strlen(CONSOLE_PREFIX);
    while (*body == ' ' || *body == '\t' || *body == '\r' || *body == '\n') {
        body++;
    }

    return body;
}

static int write_text_file(const char *path, const char *text)
{
    BPTR fh;
    size_t len;

    fh = Open((STRPTR)path, MODE_NEWFILE);
    if (!fh) {
        return FALSE;
    }

    FPuts(fh, text);
    len = strlen(text);
    if (len == 0 || (text[len - 1] != '\n' && text[len - 1] != '\r')) {
        FPuts(fh, "\n");
    }
    Close(fh);
    return TRUE;
}

static void write_handle_text(BPTR fh, const char *text)
{
    Write(fh, (char *)text, strlen(text));
}

static int write_console_scripts(
    const char *body_path,
    const char *wrapper_path,
    const char *output_path,
    const char *rc_path,
    const char *command)
{
    BPTR fh;
    const char *line_start;
    const char *line_end;
    const char *last_start;
    const char *last_end;
    const char *p;
    int has_nonspace;
    int last_has_redirect;

    if (!write_text_file(body_path, command)) {
        return FALSE;
    }

    fh = Open((STRPTR)wrapper_path, MODE_NEWFILE);
    if (!fh) {
        DeleteFile((STRPTR)body_path);
        return FALSE;
    }

    last_start = NULL;
    last_end = NULL;
    last_has_redirect = FALSE;
    line_start = command;
    while (*line_start) {
        line_end = line_start;
        has_nonspace = FALSE;
        while (*line_end && *line_end != '\n' && *line_end != '\r') {
            if (*line_end != ' ' && *line_end != '\t') {
                has_nonspace = TRUE;
            }
            line_end++;
        }

        if (has_nonspace) {
            last_start = line_start;
            last_end = line_end;
            last_has_redirect = FALSE;
            for (p = line_start; p < line_end; p++) {
                if (*p == '>') {
                    last_has_redirect = TRUE;
                    break;
                }
            }
        }

        while (*line_end == '\n' || *line_end == '\r') {
            line_end++;
        }
        line_start = line_end;
    }

    /*
     * Keep setup lines untouched and redirect only the final command. lmk needs
     * a real console shell, but its output can still be captured if the lmk
     * invocation itself writes to a temp file.
     */
    write_handle_text(fh, "FailAt 999\n");
    line_start = command;
    while (*line_start) {
        line_end = line_start;
        has_nonspace = FALSE;
        while (*line_end && *line_end != '\n' && *line_end != '\r') {
            if (*line_end != ' ' && *line_end != '\t') {
                has_nonspace = TRUE;
            }
            line_end++;
        }

        if (has_nonspace) {
            Write(fh, (char *)line_start, line_end - line_start);
            if (line_start == last_start && line_end == last_end && !last_has_redirect) {
                write_handle_text(fh, " >");
                write_handle_text(fh, output_path);
            }
            write_handle_text(fh, "\n");
        }

        while (*line_end == '\n' || *line_end == '\r') {
            line_end++;
        }
        line_start = line_end;
    }
    write_handle_text(fh, "echo >");
    write_handle_text(fh, rc_path);
    write_handle_text(fh, " RC $RC\n");
    write_handle_text(fh, "EndCLI\n");
    Close(fh);

    return TRUE;
}

static int stream_file_to_socket(LONG client, const char *path)
{
    BPTR fh;
    LONG n;

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        return FALSE;
    }

    for (;;) {
        n = Read(fh, io_buf, sizeof(io_buf));
        if (n > 0) {
            if (!send_frame(client, FRAME_OUTPUT, io_buf, (ULONG)n)) {
                Close(fh);
                return FALSE;
            }
        } else {
            break;
        }
    }

    Close(fh);
    return TRUE;
}

static int read_rc_file(const char *path, LONG *rc_out)
{
    BPTR fh;
    char buf[80];
    LONG n;
    char *p;

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        return FALSE;
    }

    n = Read(fh, buf, sizeof(buf) - 1);
    Close(fh);

    if (n <= 0) {
        return FALSE;
    }

    buf[n] = '\0';
    p = buf;
    while (*p && (*p < '0' || *p > '9') && *p != '-') {
        p++;
    }

    if (!*p) {
        return FALSE;
    }

    *rc_out = atol(p);
    return TRUE;
}

static void stream_console_command_to_socket(LONG client, const char *command)
{
    char body_path[80];
    char wrapper_path[80];
    char output_path[80];
    char rc_path[80];
    char shell_command[160];
    ULONG id;
    ULONG wait_count;
    LONG rc;
    APTR old_req;
    struct TagItem sys_tags[4];
    BPTR nil_fh;
    int tag;

    id = g_pipe_counter++;
    sprintf(body_path, "T:mcpbody%08lx%04lx", (ULONG)FindTask(NULL), id);
    sprintf(wrapper_path, "T:mcpwrap%08lx%04lx", (ULONG)FindTask(NULL), id);
    sprintf(output_path, "T:mcpout%08lx%04lx", (ULONG)FindTask(NULL), id);
    sprintf(rc_path, "T:mcprc%08lx%04lx", (ULONG)FindTask(NULL), id);

    DeleteFile((STRPTR)body_path);
    DeleteFile((STRPTR)wrapper_path);
    DeleteFile((STRPTR)output_path);
    DeleteFile((STRPTR)rc_path);

    if (!send_command_status(client, "running console command", command)) {
        return;
    }

    if (!write_console_scripts(body_path, wrapper_path, output_path, rc_path, command)) {
        send_status_text(client, "[amiga] could not create console command scripts\n");
        send_exit_frame(client, 20);
        return;
    }

    sprintf(status_buf, "[amiga] console wrapper: %s\n", wrapper_path);
    send_status_text(client, status_buf);
    sprintf(status_buf, "[amiga] console body: %s\n", body_path);
    send_status_text(client, status_buf);

    sprintf(shell_command,
            "NewShell CON:0/0/640/120/MCP-COMMAND/AUTO/CLOSE FROM %s",
            wrapper_path);

    nil_fh = Open("NIL:", MODE_NEWFILE);
    tag = 0;
    sys_tags[tag].ti_Tag = SYS_Output;
    sys_tags[tag++].ti_Data = (ULONG)nil_fh;
#ifdef SYS_Error
    sys_tags[tag].ti_Tag = SYS_Error;
    sys_tags[tag++].ti_Data = (ULONG)nil_fh;
#endif
    sys_tags[tag].ti_Tag = NP_WindowPtr;
    sys_tags[tag++].ti_Data = (ULONG)NO_DOS_REQUESTERS;
    sys_tags[tag].ti_Tag = TAG_DONE;
    sys_tags[tag].ti_Data = 0;

    old_req = disable_dos_requesters();
    rc = SystemTagList((STRPTR)shell_command, sys_tags);
    restore_dos_requesters(old_req);

    if (nil_fh) {
        Close(nil_fh);
    }

    if (rc != 0) {
        send_status_text(client, "[amiga] NewShell launch failed\n");
        send_exit_frame(client, rc);
        DeleteFile((STRPTR)body_path);
        DeleteFile((STRPTR)wrapper_path);
        DeleteFile((STRPTR)output_path);
        DeleteFile((STRPTR)rc_path);
        return;
    }

    send_status_text(client, "[amiga] console command process started\n");

    rc = 20;
    for (wait_count = 0; wait_count < CONSOLE_WAIT_SECONDS; wait_count++) {
        if (client_socket_closed(client)) {
            PutStr("[amiga] console client disconnected; returning to listener\n");
            rc = 20;
            break;
        }
        if (read_rc_file(rc_path, &rc)) {
            break;
        }
        Delay(50);
    }

    if (wait_count >= CONSOLE_WAIT_SECONDS) {
        send_status_text(client, "[amiga] console command timed out waiting for rc file\n");
        send_status_text(client, "[amiga] preserving console temp files for inspection\n");
        rc = 20;
    }

    if (!client_socket_closed(client)) {
        stream_file_to_socket(client, output_path);
        send_exit_status(client, rc);
        send_exit_frame(client, rc);
    }

    if (wait_count < CONSOLE_WAIT_SECONDS && !client_socket_closed(client)) {
        DeleteFile((STRPTR)body_path);
        DeleteFile((STRPTR)wrapper_path);
        DeleteFile((STRPTR)output_path);
        DeleteFile((STRPTR)rc_path);
    }
}

/*
 * Child process:
 *   - runs a real AmigaDOS script through Execute
 *   - writes stdout/stderr to PIPE:
 *   - records the return code
 *
 * Running a script keeps shell features such as redirection and command pipes
 * available while the outer daemon can still stream output back to TCP.
 */
static void command_child(void)
{
    struct RunState *st;
    BPTR out_fh;
    BPTR in_fh;
    struct TagItem sys_tags[5];
    int tag;
    LONG rc;
    APTR old_req;

    old_req = disable_dos_requesters();

    st = g_state;
    out_fh = 0;
    in_fh = 0;
    tag = 0;
    rc = 20;

    if (!st) {
        restore_dos_requesters(old_req);
        return;
    }

    out_fh = Open(st->pipe_name, MODE_NEWFILE);
    if (!out_fh) {
        st->rc = 20;
        st->done = TRUE;
        restore_dos_requesters(old_req);
        return;
    }

    in_fh = Open("NIL:", MODE_OLDFILE);
    if (!in_fh) {
        in_fh = Open(st->script_name, MODE_OLDFILE);
    }

    sys_tags[tag].ti_Tag = SYS_Input;
    sys_tags[tag++].ti_Data = (ULONG)in_fh;
    sys_tags[tag].ti_Tag = SYS_Output;
    sys_tags[tag++].ti_Data = (ULONG)out_fh;
#ifdef SYS_Error
    sys_tags[tag].ti_Tag = SYS_Error;
    sys_tags[tag++].ti_Data = (ULONG)out_fh;
#endif
    sys_tags[tag].ti_Tag = NP_WindowPtr;
    sys_tags[tag++].ti_Data = (ULONG)NO_DOS_REQUESTERS;
    sys_tags[tag].ti_Tag = TAG_DONE;
    sys_tags[tag].ti_Data = 0;

    rc = SystemTagList((STRPTR)st->exec_command, sys_tags);

    if (in_fh) {
        Close(in_fh);
    }

    Close(out_fh);

    st->rc = rc;
    st->done = TRUE;

    restore_dos_requesters(old_req);
}

static void stream_command_to_socket(LONG client, const char *command)
{
    struct RunState st;
    struct Process *proc;
    struct TagItem proc_tags[6];
    BPTR pipe_fh;
    LONG n;
    ULONG tries;

    pipe_fh = 0;

    memset(&st, 0, sizeof(st));
    strncpy(st.command, command, MAX_CMD);
    st.command[MAX_CMD] = '\0';
    st.done = FALSE;
    st.rc = -1;

    sprintf(st.pipe_name,
            "PIPE:mcp%08lx%04lx",
            (ULONG)FindTask(NULL),
            g_pipe_counter++);
    sprintf(st.script_name,
            "T:mcp%08lx%04lx",
            (ULONG)FindTask(NULL),
            g_pipe_counter++);
    sprintf(st.exec_command, "Execute %s", st.script_name);

    if (!send_command_status(client, "running command", st.command)) {
        return;
    }

    if (!write_command_script(&st)) {
        send_status_text(client, "[amiga] could not create command script\n");
        send_exit_frame(client, 20);
        return;
    }

    g_state = &st;

    proc_tags[0].ti_Tag = NP_Entry;
    proc_tags[0].ti_Data = (ULONG)command_child;
    proc_tags[1].ti_Tag = NP_Name;
    proc_tags[1].ti_Data = (ULONG)"MCP CLI command";
    proc_tags[2].ti_Tag = NP_StackSize;
    proc_tags[2].ti_Data = 32768;
    proc_tags[3].ti_Tag = NP_Cli;
    proc_tags[3].ti_Data = TRUE;
    proc_tags[4].ti_Tag = NP_WindowPtr;
    proc_tags[4].ti_Data = (ULONG)NO_DOS_REQUESTERS;
    proc_tags[5].ti_Tag = TAG_DONE;
    proc_tags[5].ti_Data = 0;

    proc = CreateNewProcTagList(proc_tags);

    if (!proc) {
        g_state = NULL;
        DeleteFile(st.script_name);
        send_status_text(client, "[amiga] CreateNewProcTagList() failed\n");
        send_exit_frame(client, 20);
        return;
    }

    send_status_text(client, "[amiga] command process started\n");

    /*
     * Wait briefly for the child to create/open the pipe.
     * Delay(1) is one system tick, normally 1/50th second.
     */
    for (tries = 0; tries < 250; tries++) {
        pipe_fh = Open(st.pipe_name, MODE_OLDFILE);
        if (pipe_fh) {
            break;
        }

        if (st.done) {
            break;
        }

        Delay(1);
    }

    if (!pipe_fh) {
        if (!st.done) {
            send_status_text(client, "[amiga] could not open PIPE: for reading\n");
        }

        while (!st.done && !client_socket_closed(client)) {
            Delay(1);
        }

        if (!st.done) {
            signal_process_break(proc);
            wait_for_runstate_done_or_timeout(&st, ABORT_WAIT_TICKS);
        }

        if (!client_socket_closed(client)) {
            send_exit_status(client, st.rc);
            send_exit_frame(client, st.rc);
        }
        DeleteFile(st.script_name);
        g_state = NULL;
        return;
    }

    /*
     * Read blocks until data arrives or the command closes the pipe.
     * Each block is sent immediately to the TCP client.
     */
    for (;;) {
        n = Read(pipe_fh, io_buf, sizeof(io_buf));

        if (n > 0) {
            if (!send_frame(client, FRAME_OUTPUT, io_buf, (ULONG)n)) {
                signal_process_break(proc);
                break;
            }
        } else {
            break;
        }
    }

    Close(pipe_fh);

    while (!st.done && !client_socket_closed(client)) {
        Delay(1);
    }

    if (!st.done) {
        signal_process_break(proc);
        wait_for_runstate_done_or_timeout(&st, ABORT_WAIT_TICKS);
    }

    if (!client_socket_closed(client)) {
        send_exit_status(client, st.rc);
        send_exit_frame(client, st.rc);
    }
    DeleteFile(st.script_name);
    g_state = NULL;
}

static void handle_client(LONG client)
{
    ULONG net_len;
    ULONG cmd_len;
    const char *console_command;

    if (!recv_all(client, (char *)&net_len, 4)) {
        return;
    }

    cmd_len = ntohl(net_len);

    if (cmd_len == 0 || cmd_len > MAX_CMD) {
        send_output_text(client, "Invalid command length.\n");
        send_exit_frame(client, 20);
        return;
    }

    if (!recv_all(client, cmd_buf, cmd_len)) {
        return;
    }

    cmd_buf[cmd_len] = '\0';

    if (strcmp(cmd_buf, "__mcp_daemon_quit__") == 0 ||
        strcmp(cmd_buf, "__mcp_daemon_shutdown__") == 0) {
        g_shutdown_requested = TRUE;
        send_status_text(client, "[amiga] daemon shutdown requested\n");
        send_exit_frame(client, 0);
        return;
    }

    console_command = skip_console_prefix(cmd_buf);
    if (console_command) {
        stream_console_command_to_socket(client, console_command);
    } else {
        stream_command_to_socket(client, cmd_buf);
    }
}

int main(int argc, char **argv)
{
    LONG port;
    const char *bind_ip;
    LONG server;
    LONG client;
    struct sockaddr_in addr;
    APTR old_req;

    port = 31337;
    bind_ip = "127.0.0.1";
    server = -1;

    old_req = disable_dos_requesters();

    if (argc > 1) {
        port = atol(argv[1]);
    }

    if (argc > 2) {
        bind_ip = argv[2];
    }

    SocketBase = OpenLibrary("bsdsocket.library", 4);
    if (!SocketBase) {
        PutStr("Could not open bsdsocket.library. Enable it in WinUAE.\n");
        restore_dos_requesters(old_req);
        return 20;
    }

    if (!init_socket_runtime()) {
        PutStr("setup_sockets() failed.\n");
        CloseLibrary(SocketBase);
        restore_dos_requesters(old_req);
        return 20;
    }

    server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        PutStr("socket() failed.\n");
        cleanup_socket_runtime();
        CloseLibrary(SocketBase);
        restore_dos_requesters(old_req);
        return 20;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((UWORD)port);
    addr.sin_addr.s_addr = inet_addr((char *)bind_ip);

    if (bind(server, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        PutStr("bind() failed. Try another port or bind IP.\n");
        CloseSocket(server);
        cleanup_socket_runtime();
        CloseLibrary(SocketBase);
        restore_dos_requesters(old_req);
        return 20;
    }

    if (listen(server, 1) < 0) {
        PutStr("listen() failed.\n");
        CloseSocket(server);
        cleanup_socket_runtime();
        CloseLibrary(SocketBase);
        restore_dos_requesters(old_req);
        return 20;
    }

    printf("Streaming Amiga CLI daemon listening on %s:%ld\n", bind_ip, port);
    PutStr("DOS requesters disabled for daemon and child commands.\n");

    while (!g_shutdown_requested) {
        LONG wait_result;

        wait_result = wait_for_server_socket_or_break(server);
        if (wait_result == WAIT_BREAK) {
            PutStr("Break signal received; shutting down daemon.\n");
            break;
        }

        if (wait_result == WAIT_READY) {
            client = accept(server, NULL, NULL);
            if (client >= 0) {
                handle_client(client);
                CloseSocket(client);
            }
        }
    }

    PutStr("Amiga CLI daemon exiting.\n");
    CloseSocket(server);
    cleanup_socket_runtime();
    CloseLibrary(SocketBase);
    restore_dos_requesters(old_req);

    return 0;
}
