#include <unistd.h>
#include <sys/wait.h>
#include <string.h>

//apk search -v gtk3 | grep -i -E 'demo|zenity|mousepad|leafpad'

int main(void)
{
    char *envp[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/",
                     "TERM=linux", "TZ=EET-2EEST,M3.5.0/3,M10.5.0/4", 0 };
    for (;;) {
        pid_t p = fork();
        if (p == 0) {
            if (access("/etc/getty.off", F_OK) != 0) {
                char *av[] = { "sh", 0 };
                char *ev[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/", "TERM=linux",
                               "PS1=\\w # ", "DISPLAY=:0", "SHELL=/bin/sh", 0 };
                execve("/bin/sh", av, ev);
            } else {
                char *av[] = { "getty", "38400", "tty1", "linux", 0 };
                execve("/sbin/getty", av, envp);
            }
            write(2, "init: exec failed\n", 18);
            _exit(127);
        }
        if (p < 0) { sleep(1); continue; }
        int st; pid_t w;
        while ((w = waitpid(-1, &st, 0)) >= 0 && w != p) ;          // reap every orphan until our getty is gone xorg-server, xf86-video-fbdev, xf86-input-evdev, xsetroot, xeyes, xinit, font-misc-misc, xkeyboard-config, xkbcomp
        if (WIFEXITED(st) && WEXITSTATUS(st) == 127) sleep(2);      // don't spin if getty cannot start
    }
}