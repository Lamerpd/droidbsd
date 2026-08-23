/*
 * init_main.c — PID 1 do DroidBSD.
 *
 * Primeiro processo que roda depois do kernel. Responsabilidades
 * clássicas de init, seguindo o modelo BSD (init(8) do FreeBSD),
 * simplificado pro nosso caso:
 *
 *   1) Monta filesystems essenciais (proc, algo equivalente a /dev)
 *   2) Roda os scripts de /etc/rc.d/ em ordem
 *   3) Sobe o shell principal (ou, futuramente, o service manager)
 *   4) Reinicia o shell se ele morrer (não deixa o sistema "vazio")
 *   5) Colhe (reaps) processos órfãos -- responsabilidade
 *      obrigatória de todo PID 1, senão eles viram zumbi pra sempre
 *
 * IMPORTANTE: mount()/reboot() ainda NÃO foram traduzidos no
 * translate/libc-stubs/ (foram usadas syscall só de I/O, memória,
 * processo, rede, stat, sinal, select/poll, aio até agora -- mount
 * ficou de fora). Esse arquivo já escreve assumindo que vão
 * existir, mas o stub de tradução delas ainda é trabalho pendente
 * antes disso compilar de verdade contra a libc traduzida.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>

#define RC_D_PATH   "/etc/rc.d"
#define SHELL_PATH  "/bin/sh"
#define LOG_PATH    "/var/log/init.log"

static FILE *log_fp = NULL;

static void log_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (log_fp) {
        vfprintf(log_fp, fmt, ap);
        fflush(log_fp);
    }
    va_end(ap);
    /* também manda pro stdout/console, já que log em disco pode
       não estar disponível ainda nos primeiros segundos de boot */
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

/*
 * mount_essential — monta os filesystems que o resto do boot
 * depende de existir. Sem isso, quase nada funciona (rc.d não lê
 * arquivo, processos não conseguem ver /proc, etc).
 */
static int mount_essential(void) {
    struct { const char *src, *target, *fstype; unsigned long flags; } mounts[] = {
        { "proc",   "/proc",  "proc",    0 },
        { "devtmpfs", "/dev", "devtmpfs", 0 },
        { "tmpfs",  "/tmp",   "tmpfs",   0 },
        { "tmpfs",  "/var/run", "tmpfs", 0 },
    };
    int n = sizeof(mounts) / sizeof(mounts[0]);

    for (int i = 0; i < n; i++) {
        if (mount(mounts[i].src, mounts[i].target, mounts[i].fstype,
                   mounts[i].flags, NULL) < 0) {
            /* não aborta o boot por causa de UM mount falhar --
               loga e continua, pode ser que já esteja montado
               (kernel as vezes já monta devtmpfs sozinho) */
            log_msg("init: aviso -- mount de %s em %s falhou: %s\n",
                    mounts[i].fstype, mounts[i].target, strerror(errno));
        } else {
            log_msg("init: montado %s em %s\n", mounts[i].fstype, mounts[i].target);
        }
    }
    return 0;
}

/*
 * run_rc_scripts — executa, em ordem alfabética, cada script
 * executável dentro de /etc/rc.d/. Convenção BSD clássica: nome do
 * arquivo prefixado com número decide a ordem (ex: 01_hostname,
 * 10_network, 50_gui...).
 */
static void run_rc_scripts(void) {
    DIR *d = opendir(RC_D_PATH);
    if (!d) {
        log_msg("init: não abriu %s: %s (pulando scripts de boot)\n",
                RC_D_PATH, strerror(errno));
        return;
    }

    /* junta os nomes num array pra ordenar antes de rodar --
       readdir não garante ordem alfabética sozinho */
    char *names[256];
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < 256) {
        if (ent->d_name[0] == '.') continue;
        names[count++] = strdup(ent->d_name);
    }
    closedir(d);

    /* ordenação simples (bubble sort -- lista pequena, não precisa
       de nada sofisticado aqui) */
    for (int i = 0; i < count - 1; i++)
        for (int j = 0; j < count - i - 1; j++)
            if (strcmp(names[j], names[j + 1]) > 0) {
                char *tmp = names[j];
                names[j] = names[j + 1];
                names[j + 1] = tmp;
            }

    for (int i = 0; i < count; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", RC_D_PATH, names[i]);

        pid_t pid = fork();
        if (pid == 0) {
            execl(path, path, NULL);
            /* só chega aqui se execl falhar */
            _exit(127);
        } else if (pid > 0) {
            int status;
            waitpid(pid, &status, 0);
            log_msg("init: rc.d/%s terminou (status %d)\n",
                    names[i], WEXITSTATUS(status));
        } else {
            log_msg("init: fork falhou pro script %s: %s\n",
                    names[i], strerror(errno));
        }
        free(names[i]);
    }
}

/*
 * spawn_shell — sobe o processo principal do sistema (por ora, o
 * shell; no futuro, o service manager que sobe a GUI). Devolve o
 * PID do processo criado.
 */
static pid_t spawn_shell(void) {
    pid_t pid = fork();
    if (pid == 0) {
        /* processo filho: vira o shell */
        char *argv[] = { SHELL_PATH, NULL };
        char *envp[] = { "PATH=/bin:/sbin:/usr/bin:/usr/sbin", "HOME=/root", NULL };
        execve(SHELL_PATH, argv, envp);
        /* só chega aqui se execve falhar */
        log_msg("init: FALHA CRÍTICA -- não conseguiu executar %s: %s\n",
                SHELL_PATH, strerror(errno));
        _exit(1);
    }
    return pid;
}

/*
 * reap_zombies — colhe qualquer processo órfão que termine, sem
 * bloquear. Chamado depois de cada evento relevante, e também
 * poderia ser ligado a um handler de SIGCHLD pra reagir na hora.
 */
static void reap_zombies(void) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        log_msg("init: colheu processo órfão pid=%d status=%d\n", pid, status);
    }
}

int main(void) {
    if (getpid() != 1) {
        fprintf(stderr, "init: aviso -- não estou rodando como PID 1 "
                        "(pid real: %d). Rodando mesmo assim, mas isso "
                        "só deveria acontecer em teste manual.\n", getpid());
    }

    /* tenta abrir o log; se /var/log ainda não existir (mount pode
       não ter rodado ainda), segue sem log em arquivo, só stdout */
    log_fp = fopen(LOG_PATH, "a");

    log_msg("=== DroidBSD init iniciando (pid=%d) ===\n", getpid());

    mount_essential();
    run_rc_scripts();

    log_msg("init: subindo shell principal\n");
    pid_t shell_pid = spawn_shell();

    /* loop principal: espera qualquer processo terminar. Se for o
       shell principal, reinicia. Se for outro (órfão), só colhe. */
    while (1) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);

        if (pid < 0) {
            if (errno == EINTR) continue;
            log_msg("init: waitpid falhou: %s\n", strerror(errno));
            continue;
        }

        if (pid == shell_pid) {
            log_msg("init: shell principal terminou (status %d) -- reiniciando\n",
                    WEXITSTATUS(status));
            shell_pid = spawn_shell();
        } else {
            log_msg("init: colheu processo órfão pid=%d\n", pid);
        }
    }

    return 0; /* nunca alcançado -- init não deveria sair */
}
