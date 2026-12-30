#define _GNU_SOURCE
#include "appd.h"
#include <OpenWave/OpenWaveIdentity.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* A shell that crashed leaves its socket file behind, so ask who is listening on it. */
static gboolean listens(Manager *m, guint pid)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (g_snprintf(address.sun_path, sizeof address.sun_path, "%s/%s", m->runtime, appd_wayland_socket())
            >= (int)sizeof address.sun_path) return FALSE;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return FALSE;
    struct ucred peer; socklen_t size = sizeof peer;
    gboolean okay = !connect(fd, (struct sockaddr *)&address, sizeof address)
        && !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && size == sizeof peer
        && peer.uid == m->uid && peer.pid == (pid_t)pid;
    close(fd); return okay;
}

/* Ocean registers here and says itself when its first picture is on the screen. Any other shell
 * doesn't have to know about appd: the session is ready as soon as its Wayland socket answers. */
gboolean appd_session_update(gpointer data)
{
    Manager *m = data;
    if (m->renderer || m->quitting) return G_SOURCE_CONTINUE;
    guint pid = openwave_current_shell_pid();
    if (m->shell_pid && pid != m->shell_pid) {
        g_message("appd: shell pid=%u has ended", m->shell_pid);
        appd_renderer_lost(m);
    }
    if (m->ready || !pid || !listens(m, pid) || !appd_publish_sockets(m)) return G_SOURCE_CONTINUE;
    m->shell_pid = pid; m->ready = TRUE;
    g_message("appd: session-ready=true runtime=%s shell-pid=%u", m->runtime, pid);
    return G_SOURCE_CONTINUE;
}
