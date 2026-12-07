/* 
 * tsh - A tiny shell program with job control
 * 
 * Runs foreground and background commands, handles job-control signals,
 * and redirects standard input and output.
 *
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#include <sys/types.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <errno.h>
#include <stdarg.h>
#include <limits.h>

/* Misc manifest constants */
#define MAXLINE    1024   /* max line size */
#define MAXARGS     128   /* max args on a command line */
#define MAXJOBS      16   /* max jobs at any point in time */
#define MAXJID    1<<16   /* max job ID */

/* Job states */
#define UNDEF         0   /* undefined */
#define FG            1   /* running in foreground */
#define BG            2   /* running in background */
#define ST            3   /* stopped */

/* 
 * Jobs states: FG (foreground), BG (background), ST (stopped)
 * Job state transitions and enabling actions:
 *     FG -> ST  : ctrl-z
 *     ST -> FG  : fg command
 *     ST -> BG  : bg command
 *     BG -> FG  : fg command
 * At most 1 job can be in the FG state.
 */

/* Parsing states */
#define ST_NORMAL   0x0   /* next token is an argument */
#define ST_INFILE   0x1   /* next token is the input file */
#define ST_OUTFILE  0x2   /* next token is the output file */

/* Global variables */
extern char **environ;      /* defined in libc */
char prompt[] = "tsh> ";    /* command line prompt (DO NOT CHANGE) */
int verbose = 0;            /* if true, print additional output */
int nextjid = 1;            /* next job ID to allocate */
char sbuf[MAXLINE];         /* for composing sprintf messages */

struct job_t {              /* The job struct */
    pid_t pid;              /* job PID */
    int jid;                /* job ID [1, 2, ...] */
    int state;              /* UNDEF, BG, FG, or ST */
    char cmdline[MAXLINE];  /* command line */
};
struct job_t job_list[MAXJOBS]; /* The job list */
static sigset_t job_signals;    /* Signals that access the job list */

struct cmdline_tokens {
    int argc;               /* Number of arguments */
    char *argv[MAXARGS];    /* The arguments list */
    char *infile;           /* The input file */
    char *outfile;          /* The output file */
    enum builtins_t {       /* Indicates if argv[0] is a builtin command */
        BUILTIN_NONE,
        BUILTIN_QUIT,
        BUILTIN_JOBS,
        BUILTIN_BG,
        BUILTIN_FG,
        BUILTIN_KILL,
        BUILTIN_NOHUP} builtins;
};

/* End global variables */

/* Function prototypes */
void eval(char *cmdline);

void sigchld_handler(int sig);
void sigtstp_handler(int sig);
void sigint_handler(int sig);

/* Here are helper routines that we've provided for you */
int parseline(const char *cmdline, struct cmdline_tokens *tok); 
void sigquit_handler(int sig);

void clearjob(struct job_t *job);
void initjobs(struct job_t *job_list);
int maxjid(struct job_t *job_list); 
int addjob(struct job_t *job_list, pid_t pid, int state, char *cmdline);
int deletejob(struct job_t *job_list, pid_t pid); 
pid_t fgpid(struct job_t *job_list);
struct job_t *getjobpid(struct job_t *job_list, pid_t pid);
struct job_t *getjobjid(struct job_t *job_list, int jid); 
int pid2jid(pid_t pid); 
void listjobs(struct job_t *job_list, int output_fd);

void usage(void);
void unix_error(char *msg);
void app_error(char *msg);
ssize_t sio_puts(char s[]);
ssize_t sio_putl(long v);
ssize_t sio_put(const char *fmt, ...);
void sio_error(char s[]);

typedef void handler_t(int);
handler_t *Signal(int signum, handler_t *handler);


/*
 * main - The shell's main routine 
 */
int 
main(int argc, char **argv) 
{
    char c;
    char cmdline[MAXLINE];    /* cmdline for fgets */
    int emit_prompt = 1; /* emit prompt (default) */

    /* Redirect stderr to stdout (so that driver will get all output
     * on the pipe connected to stdout) */
    if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0)
        unix_error("dup2");

    /* Parse the command line */
    while ((c = getopt(argc, argv, "hvp")) != EOF) {
        switch (c) {
        case 'h':             /* print help message */
            usage();
            break;
        case 'v':             /* emit additional diagnostic info */
            verbose = 1;
            break;
        case 'p':             /* don't print a prompt */
            emit_prompt = 0;  /* handy for automatic testing */
            break;
        default:
            usage();
        }
    }

    /* Keep job-control handlers inactive until initialization finishes. */
    if (sigemptyset(&job_signals) < 0 ||
        sigaddset(&job_signals, SIGCHLD) < 0 ||
        sigaddset(&job_signals, SIGINT) < 0 ||
        sigaddset(&job_signals, SIGTSTP) < 0 ||
        sigprocmask(SIG_BLOCK, &job_signals, NULL) < 0)
        unix_error("initialize signal mask");

    /* Install the signal handlers */

    /* These are the ones you will need to implement */
    Signal(SIGINT,  sigint_handler);   /* ctrl-c */
    Signal(SIGTSTP, sigtstp_handler);  /* ctrl-z */
    Signal(SIGCHLD, sigchld_handler);  /* Terminated or stopped child */
    Signal(SIGTTIN, SIG_IGN);
    Signal(SIGTTOU, SIG_IGN);

    /* This one provides a clean way to kill the shell */
    Signal(SIGQUIT, sigquit_handler); 

    /* Initialize the job list */
    initjobs(job_list);
    if (sigprocmask(SIG_UNBLOCK, &job_signals, NULL) < 0)
        unix_error("sigprocmask");

    /* Execute the shell's read/eval loop */
    while (1) {

        if (emit_prompt) {
            printf("%s", prompt);
            fflush(stdout);
        }
        if (fgets(cmdline, MAXLINE, stdin) == NULL) {
            if (ferror(stdin))
                app_error("fgets error");

            /* End of file (ctrl-d). */
            putchar('\n');
            fflush(stdout);
            return 0;
        }

        cmdline[strcspn(cmdline, "\n")] = '\0';
        eval(cmdline);
        fflush(stdout);
    } 
    
    exit(0); /* control never reaches here */
}

/*
 * Wait for the foreground job to stop or leave the job list.
 * The caller has blocked job signals, so the test and sleep cannot race
 * with the handler. sigsuspend unblocks the signals while sleeping.
 */
static void wait_for_foreground(pid_t pid, const sigset_t *previous_mask)
{
    while (fgpid(job_list) == pid) {
        if (sigsuspend(previous_mask) < 0 && errno != EINTR)
            unix_error("sigsuspend");
    }
}

/* Open a command's output file, replacing its previous contents. */
static int open_output(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        fprintf(stderr, "Error: %s Couldn't open file\n", path);
    return fd;
}

/* Print jobs to a file or to the shell's unchanged standard output. */
static void print_jobs(const char *path)
{
    int fd = STDOUT_FILENO;
    sigset_t previous_mask;

    if (path != NULL) {
        fd = open_output(path);
        if (fd < 0)
            return;
    }

    if (sigprocmask(SIG_BLOCK, &job_signals, &previous_mask) < 0)
        unix_error("sigprocmask");
    listjobs(job_list, fd);
    if (sigprocmask(SIG_SETMASK, &previous_mask, NULL) < 0)
        unix_error("sigprocmask");

    if (path != NULL && close(fd) < 0)
        perror("close");
}

/* Report a failed job lookup or a job that exited before kill reached it. */
static void report_missing_job(const char *arg, int id, int group)
{
    if (*arg == '%') {
        printf("%s: %s\n", arg,
               group ? "No such process group" : "No such job");
    } else {
        printf("(%d): %s\n", id,
               group ? "No such process group" : "No such process");
    }
}

/*
 * Handle bg, fg, and kill with job signals blocked so a handler cannot
 * remove the selected job while the command is acting on it.
 */
static void control_job(const struct cmdline_tokens *tok,
                        const sigset_t *previous_mask)
{
    const char *command = tok->argv[0];
    const char *arg = tok->argv[1];

    if (arg == NULL) {
        printf("%s command requires PID or %%jobid argument\n", command);
        return;
    }

    const char *number = *arg == '%' ? arg + 1 : arg;
    char *end;
    errno = 0;
    long value = strtol(number, &end, 10);
    if (end == number || *end != '\0' || errno == ERANGE ||
        value < -INT_MAX || value > INT_MAX) {
        printf("%s: argument must be a PID or %%jobid\n", command);
        return;
    }

    int is_kill = tok->builtins == BUILTIN_KILL;
    int group = is_kill && value < 0;
    int id = group ? -value : value;
    struct job_t *job = *arg == '%' ? getjobjid(job_list, id)
                                    : getjobpid(job_list, id);
    if (job == NULL) {
        report_missing_job(arg, id, group);
        return;
    }

    pid_t pid = job->pid;
    pid_t target = is_kill && !group ? pid : -pid;
    if (kill(target, is_kill ? SIGTERM : SIGCONT) < 0) {
        if (errno == ESRCH)
            report_missing_job(arg, id, group);
        else
            perror(command);
        return;
    }

    if (tok->builtins == BUILTIN_BG) {
        job->state = BG;
        printf("[%d] (%d) %s\n", job->jid, pid, job->cmdline);
    } else if (tok->builtins == BUILTIN_FG) {
        job->state = FG;
        wait_for_foreground(pid, previous_mask);
    }
}

/* Install an open descriptor as standard input or output in the child. */
static void redirect_fd(int fd, int destination)
{
    if (fd == destination)
        return;
    if (dup2(fd, destination) < 0) {
        perror("dup2");
        _exit(1);
    }
    if (close(fd) < 0) {
        perror("close");
        _exit(1);
    }
}

/* Set up the child's process group, signal state, and I/O, then exec. */
static void run_child(const struct cmdline_tokens *tok,
                      const sigset_t *previous_mask)
{
    if (setpgid(0, 0) < 0) {
        perror("setpgid");
        _exit(1);
    }

    Signal(SIGCHLD, SIG_DFL);
    Signal(SIGINT, SIG_DFL);
    Signal(SIGTSTP, SIG_DFL);
    Signal(SIGQUIT, SIG_DFL);
    Signal(SIGTTIN, SIG_DFL);
    Signal(SIGTTOU, SIG_DFL);

    char *const *argv = tok->argv;
    if (tok->builtins == BUILTIN_NOHUP) {
        Signal(SIGHUP, SIG_IGN);
        argv++;
    }
    if (sigprocmask(SIG_SETMASK, previous_mask, NULL) < 0) {
        perror("sigprocmask");
        _exit(1);
    }

    if (tok->infile != NULL) {
        int fd = open(tok->infile, O_RDONLY);
        if (fd < 0) {
            dprintf(STDERR_FILENO, "Error: %s %s\n", tok->infile,
                    strerror(errno));
            _exit(1);
        }
        redirect_fd(fd, STDIN_FILENO);
    }
    if (tok->outfile != NULL) {
        int fd = open_output(tok->outfile);
        if (fd < 0)
            _exit(1);
        redirect_fd(fd, STDOUT_FILENO);
    }

    execve(argv[0], argv, environ);
    if (errno == ENOENT || errno == ENOTDIR)
        dprintf(STDERR_FILENO, "%s: Command not found\n", argv[0]);
    else
        perror(argv[0]);
    _exit(1);
}

/*
 * Start a new job while its signals are blocked. Both sides establish the
 * group so the parent can address it even if it runs before the child.
 */
static void start_job(char *cmdline, const struct cmdline_tokens *tok, int bg,
                      const sigset_t *previous_mask)
{
    int slot = 0;
    while (slot < MAXJOBS && job_list[slot].pid != 0)
        slot++;
    if (slot == MAXJOBS) {
        printf("Tried to create too many jobs\n");
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return;
    }
    if (pid == 0)
        run_child(tok, previous_mask);

    if (setpgid(pid, pid) < 0 && errno != EACCES && errno != ESRCH)
        unix_error("setpgid");

    if (!addjob(job_list, pid, bg ? BG : FG, cmdline)) {
        if (kill(-pid, SIGKILL) < 0 && errno != ESRCH)
            perror("kill");
        return;
    }

    if (bg) {
        printf("[%d] (%d) %s\n", pid2jid(pid), pid, cmdline);
        fflush(stdout);
    } else {
        wait_for_foreground(pid, previous_mask);
    }
}

/* Parse a command, dispatch built-ins, and start external programs. */
void eval(char *cmdline)
{
    struct cmdline_tokens tok;
    int bg = parseline(cmdline, &tok);
    if (bg < 0 || tok.argc == 0)
        return;

    if (tok.builtins == BUILTIN_QUIT)
        exit(0);
    if (tok.builtins == BUILTIN_JOBS) {
        print_jobs(tok.outfile);
        return;
    }
    if (tok.builtins == BUILTIN_NOHUP && tok.argc == 1) {
        printf("nohup command requires an executable path\n");
        return;
    }

    sigset_t previous_mask;
    if (sigprocmask(SIG_BLOCK, &job_signals, &previous_mask) < 0)
        unix_error("sigprocmask");

    switch (tok.builtins) {
    case BUILTIN_BG:
    case BUILTIN_FG:
    case BUILTIN_KILL:
        control_job(&tok, &previous_mask);
        fflush(stdout);
        break;
    default:
        start_job(cmdline, &tok, bg, &previous_mask);
        break;
    }

    if (sigprocmask(SIG_SETMASK, &previous_mask, NULL) < 0)
        unix_error("sigprocmask");
}

/* 
 * parseline - Parse the command line and build the argv array.
 * 
 * Parameters:
 *   cmdline:  The command line, in the form:
 *
 *                command [arguments...] [< infile] [> oufile] [&]
 *
 *   tok:      Pointer to a cmdline_tokens structure. The elements of this
 *             structure will be populated with the parsed tokens. Characters 
 *             enclosed in single or double quotes are treated as a single
 *             argument. 
 * Returns:
 *   1:        if the user has requested a BG job
 *   0:        if the user has requested a FG job  
 *  -1:        if cmdline is incorrectly formatted
 * 
 * Note:       The string elements of tok (e.g., argv[], infile, outfile) 
 *             are statically allocated inside parseline() and will be 
 *             overwritten the next time this function is invoked.
 */
int 
parseline(const char *cmdline, struct cmdline_tokens *tok) 
{

    static char array[MAXLINE];          /* holds local copy of command line */
    const char delims[10] = " \t\r\n";   /* argument delimiters (white-space) */
    char *buf = array;                   /* ptr that traverses command line */
    char *next;                          /* ptr to the end of the current arg */
    char *endbuf;                        /* ptr to end of cmdline string */
    int is_bg;                           /* background job? */

    int parsing_state;                   /* indicates if the next token is the
                                            input or output file */

    if (cmdline == NULL) {
        (void) fprintf(stderr, "Error: command line is NULL\n");
        return -1;
    }

    (void) strncpy(buf, cmdline, MAXLINE);
    endbuf = buf + strlen(buf);

    tok->infile = NULL;
    tok->outfile = NULL;

    /* Build the argv list */
    parsing_state = ST_NORMAL;
    tok->argc = 0;

    while (buf < endbuf) {
        /* Skip the white-spaces */
        buf += strspn (buf, delims);
        if (buf >= endbuf) break;

        /* Check for I/O redirection specifiers */
        if (*buf == '<') {
            if (tok->infile) {
                (void) fprintf(stderr, "Error: Ambiguous I/O redirection\n");
                return -1;
            }
            parsing_state |= ST_INFILE;
            buf++;
            continue;
        }
        if (*buf == '>') {
            if (tok->outfile) {
                (void) fprintf(stderr, "Error: Ambiguous I/O redirection\n");
                return -1;
            }
            parsing_state |= ST_OUTFILE;
            buf ++;
            continue;
        }

        if (*buf == '\'' || *buf == '\"') {
            /* Detect quoted tokens */
            buf++;
            next = strchr (buf, *(buf-1));
        } else {
            /* Find next delimiter */
            next = buf + strcspn (buf, delims);
        }
        
        if (next == NULL) {
            /* Returned by strchr(); this means that the closing
               quote was not found. */
            (void) fprintf (stderr, "Error: unmatched %c.\n", *(buf-1));
            return -1;
        }

        /* Terminate the token */
        *next = '\0';

        /* Record the token as either the next argument or the i/o file */
        switch (parsing_state) {
        case ST_NORMAL:
            tok->argv[tok->argc++] = buf;
            break;
        case ST_INFILE:
            tok->infile = buf;
            break;
        case ST_OUTFILE:
            tok->outfile = buf;
            break;
        default:
            (void) fprintf(stderr, "Error: Ambiguous I/O redirection\n");
            return -1;
        }
        parsing_state = ST_NORMAL;

        /* Check if argv is full */
        if (tok->argc >= MAXARGS-1) break;

        buf = next + 1;
    }

    if (parsing_state != ST_NORMAL) {
        (void) fprintf(stderr,
                       "Error: must provide file name for redirection\n");
        return -1;
    }

    /* The argument list must end with a NULL pointer */
    tok->argv[tok->argc] = NULL;

    if (tok->argc == 0)  /* ignore blank line */
        return 1;

    if (!strcmp(tok->argv[0], "quit")) {                 /* quit command */
        tok->builtins = BUILTIN_QUIT;
    } else if (!strcmp(tok->argv[0], "jobs")) {          /* jobs command */
        tok->builtins = BUILTIN_JOBS;
    } else if (!strcmp(tok->argv[0], "bg")) {            /* bg command */
        tok->builtins = BUILTIN_BG;
    } else if (!strcmp(tok->argv[0], "fg")) {            /* fg command */
        tok->builtins = BUILTIN_FG;
    } else if (!strcmp(tok->argv[0], "kill")) {          /* kill command */
        tok->builtins = BUILTIN_KILL;
    } else if (!strcmp(tok->argv[0], "nohup")) {          /* nohup command */
        tok->builtins = BUILTIN_NOHUP;
    } else {
        tok->builtins = BUILTIN_NONE;
    }

    /* Should the job run in the background? */
    if ((is_bg = (*tok->argv[tok->argc-1] == '&')) != 0)
        tok->argv[--tok->argc] = NULL;

    return is_bg;
}


/*****************
 * Signal handlers
 *****************/

/*
 * Consume all available child status changes because multiple changes can
 * arrive as a single SIGCHLD. Signal masks serialize job-list access.
 */
void sigchld_handler(int sig)
{
    int saved_errno = errno;
    int status;

    for (;;) {
        pid_t pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid < 0 && errno == EINTR)
            continue;
        if (pid <= 0) {
            if (pid < 0 && errno != ECHILD)
                sio_puts("waitpid failed\n");
            break;
        }

        struct job_t *job = getjobpid(job_list, pid);
        if (job == NULL)
            continue;

        if (WIFSTOPPED(status)) {
            job->state = ST;
            sio_put("Job [%d] (%d) stopped by signal %d\n",
                    job->jid, pid, WSTOPSIG(status));
        } else if (WIFCONTINUED(status)) {
            if (job->state == ST)
                job->state = BG;
        } else {
            if (WIFSIGNALED(status))
                sio_put("Job [%d] (%d) terminated by signal %d\n",
                        job->jid, pid, WTERMSIG(status));
            deletejob(job_list, pid);
        }
    }
    errno = saved_errno;
}

/* Send a terminal signal to the current foreground process group. */
static void forward_signal(int sig)
{
    int saved_errno = errno;
    pid_t pid = fgpid(job_list);

    if (pid != 0 && kill(-pid, sig) < 0 && errno != ESRCH)
        sio_puts("could not signal the foreground process group\n");
    errno = saved_errno;
}

/* Relay Ctrl-C to the foreground job. */
void sigint_handler(int sig)
{
    forward_signal(sig);
}

/* Relay Ctrl-Z to the foreground job. */
void sigtstp_handler(int sig)
{
    forward_signal(sig);
}

/*
 * sigquit_handler - The driver program can gracefully terminate the
 *    child shell by sending it a SIGQUIT signal.
 */
void 
sigquit_handler(int sig) 
{
    sio_error("Terminating after receipt of SIGQUIT signal\n");
}



/*********************
 * End signal handlers
 *********************/

/***********************************************
 * Helper routines that manipulate the job list
 **********************************************/

/* clearjob - Clear the entries in a job struct */
void 
clearjob(struct job_t *job) {
    job->pid = 0;
    job->jid = 0;
    job->state = UNDEF;
    job->cmdline[0] = '\0';
}

/* initjobs - Initialize the job list */
void 
initjobs(struct job_t *job_list) {
    int i;

    for (i = 0; i < MAXJOBS; i++)
        clearjob(&job_list[i]);
}

/* maxjid - Returns largest allocated job ID */
int 
maxjid(struct job_t *job_list) 
{
    int i, max=0;

    for (i = 0; i < MAXJOBS; i++)
        if (job_list[i].jid > max)
            max = job_list[i].jid;
    return max;
}

/* addjob - Add a job to the job list */
int 
addjob(struct job_t *job_list, pid_t pid, int state, char *cmdline) 
{
    int i;

    if (pid < 1)
        return 0;

    for (i = 0; i < MAXJOBS; i++) {
        if (job_list[i].pid == 0) {
            /* A wrapped ID can still be in use by a long-running job. */
            while (getjobjid(job_list, nextjid) != NULL)
                nextjid = nextjid % MAXJOBS + 1;

            job_list[i].pid = pid;
            job_list[i].state = state;
            job_list[i].jid = nextjid;
            nextjid = nextjid % MAXJOBS + 1;
            strcpy(job_list[i].cmdline, cmdline);
            if(verbose){
                printf("Added job [%d] %d %s\n",
                       job_list[i].jid,
                       job_list[i].pid,
                       job_list[i].cmdline);
            }
            return 1;
        }
    }
    printf("Tried to create too many jobs\n");
    return 0;
}

/* deletejob - Delete a job whose PID=pid from the job list */
int 
deletejob(struct job_t *job_list, pid_t pid) 
{
    int i;

    if (pid < 1)
        return 0;

    for (i = 0; i < MAXJOBS; i++) {
        if (job_list[i].pid == pid) {
            clearjob(&job_list[i]);
            nextjid = maxjid(job_list) % MAXJOBS + 1;
            return 1;
        }
    }
    return 0;
}

/* fgpid - Return PID of current foreground job, 0 if no such job */
pid_t 
fgpid(struct job_t *job_list) {
    int i;

    for (i = 0; i < MAXJOBS; i++)
        if (job_list[i].state == FG)
            return job_list[i].pid;
    return 0;
}

/* getjobpid  - Find a job (by PID) on the job list */
struct job_t 
*getjobpid(struct job_t *job_list, pid_t pid) {
    int i;

    if (pid < 1)
        return NULL;
    for (i = 0; i < MAXJOBS; i++)
        if (job_list[i].pid == pid)
            return &job_list[i];
    return NULL;
}

/* getjobjid  - Find a job (by JID) on the job list */
struct job_t *getjobjid(struct job_t *job_list, int jid) 
{
    int i;

    if (jid < 1)
        return NULL;
    for (i = 0; i < MAXJOBS; i++)
        if (job_list[i].jid == jid)
            return &job_list[i];
    return NULL;
}

/* pid2jid - Map process ID to job ID */
int 
pid2jid(pid_t pid) 
{
    int i;

    if (pid < 1)
        return 0;
    for (i = 0; i < MAXJOBS; i++)
        if (job_list[i].pid == pid) {
            return job_list[i].jid;
        }
    return 0;
}

/* listjobs - Print the job list */
void 
listjobs(struct job_t *job_list, int output_fd) 
{
    int i;
    char buf[MAXLINE << 2];

    for (i = 0; i < MAXJOBS; i++) {
        memset(buf, '\0', MAXLINE);
        if (job_list[i].pid != 0) {
            sprintf(buf, "[%d] (%d) ", job_list[i].jid, job_list[i].pid);
            if(write(output_fd, buf, strlen(buf)) < 0) {
                fprintf(stderr, "Error writing to output file\n");
                exit(1);
            }
            memset(buf, '\0', MAXLINE);
            switch (job_list[i].state) {
            case BG:
                sprintf(buf, "Running    ");
                break;
            case FG:
                sprintf(buf, "Foreground ");
                break;
            case ST:
                sprintf(buf, "Stopped    ");
                break;
            default:
                sprintf(buf, "listjobs: Internal error: job[%d].state=%d ",
                        i, job_list[i].state);
            }
            if(write(output_fd, buf, strlen(buf)) < 0) {
                fprintf(stderr, "Error writing to output file\n");
                exit(1);
            }
            memset(buf, '\0', MAXLINE);
            sprintf(buf, "%s\n", job_list[i].cmdline);
            if(write(output_fd, buf, strlen(buf)) < 0) {
                fprintf(stderr, "Error writing to output file\n");
                exit(1);
            }
        }
    }
}
/******************************
 * end job list helper routines
 ******************************/


/***********************
 * Other helper routines
 ***********************/

/*
 * usage - print a help message
 */
void 
usage(void) 
{
    printf("Usage: shell [-hvp]\n");
    printf("   -h   print this message\n");
    printf("   -v   print additional diagnostic information\n");
    printf("   -p   do not emit a command prompt\n");
    exit(1);
}

/*
 * unix_error - unix-style error routine
 */
void 
unix_error(char *msg)
{
    fprintf(stdout, "%s: %s\n", msg, strerror(errno));
    exit(1);
}

/*
 * app_error - application-style error routine
 */
void 
app_error(char *msg)
{
    fprintf(stdout, "%s\n", msg);
    exit(1);
}

/* Private sio_functions */
/* sio_reverse - Reverse a string (from K&R) */
static void sio_reverse(char s[])
{
    int c, i, j;

    for (i = 0, j = strlen(s)-1; i < j; i++, j--) {
        c = s[i];
        s[i] = s[j];
        s[j] = c;
    }
}

/* sio_ltoa - Convert long to base b string (from K&R) */
static void sio_ltoa(long v, char s[], int b) 
{
    int c, i = 0;
    
    do {  
        s[i++] = ((c = (v % b)) < 10)  ?  c + '0' : c - 10 + 'a';
    } while ((v /= b) > 0);
    s[i] = '\0';
    sio_reverse(s);
}

/* sio_strlen - Return length of string (from K&R) */
static size_t sio_strlen(const char s[])
{
    int i = 0;

    while (s[i] != '\0')
        ++i;
    return i;
}

/* sio_copy - Copy len chars from fmt to s (by Ding Rui) */
void sio_copy(char *s, const char *fmt, size_t len)
{
    if(!len)
        return;

    for(size_t i = 0;i < len;i++)
        s[i] = fmt[i];
}

/* Public Sio functions */
ssize_t sio_puts(char s[]) /* Put string */
{
    return write(STDOUT_FILENO, s, sio_strlen(s));
}

ssize_t sio_putl(long v) /* Put long */
{
    char s[128];
    
    sio_ltoa(v, s, 10); /* Based on K&R itoa() */ 
    return sio_puts(s);
}

ssize_t sio_put(const char *fmt, ...) // Put to the console. only understands %d
{
  va_list ap;
  char str[MAXLINE]; // formatted string
  char arg[128];
  const char *mess = "sio_put: Line too long!\n";
  int i = 0, j = 0;
  int sp = 0;
  int v;

  if (fmt == 0)
    return -1;

  va_start(ap, fmt);
  while(fmt[j]){
    if(fmt[j] != '%'){
        j++;
        continue;
    }

    sio_copy(str + sp, fmt + i, j - i);
    sp += j - i;

    switch(fmt[j + 1]){
    case 0:
    		va_end(ap);
        if(sp >= MAXLINE){
            write(STDOUT_FILENO, mess, sio_strlen(mess));
            return -1;
        }
        
        str[sp] = 0;
        return write(STDOUT_FILENO, str, sp);

    case 'd':
        v = va_arg(ap, int);
        sio_ltoa(v, arg, 10);
        sio_copy(str + sp, arg, sio_strlen(arg));
        sp += sio_strlen(arg);
        i = j + 2;
        j = i;
        break;

    case '%':
        sio_copy(str + sp, "%", 1);
        sp += 1;
        i = j + 2;
        j = i;
        break;

    default:
        sio_copy(str + sp, fmt + j, 2);
        sp += 2;
        i = j + 2;
        j = i;
        break;
    }
  } // end while

  sio_copy(str + sp, fmt + i, j - i);
  sp += j - i;

	va_end(ap);
  if(sp >= MAXLINE){
    write(STDOUT_FILENO, mess, sio_strlen(mess));
    return -1;
  }
  
  str[sp] = 0;
  return write(STDOUT_FILENO, str, sp);
}

void sio_error(char s[]) /* Put error message and exit */
{
    sio_puts(s);
    _exit(1);
}

/*
 * Signal - wrapper for the sigaction function
 */
handler_t 
*Signal(int signum, handler_t *handler) 
{
    struct sigaction action, old_action;

    action.sa_handler = handler;  
    if (handler == sigchld_handler || handler == sigint_handler ||
        handler == sigtstp_handler) {
        action.sa_mask = job_signals;
    } else if (sigemptyset(&action.sa_mask) < 0) {
        unix_error("sigemptyset");
    }
    action.sa_flags = SA_RESTART; /* restart syscalls if possible */

    if (sigaction(signum, &action, &old_action) < 0)
        unix_error("Signal error");
    return (old_action.sa_handler);
}

