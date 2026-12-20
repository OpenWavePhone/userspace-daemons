#include "../../../../../OceanLauncher/OceanLauncher/AppController.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QElapsedTimer>
#include <QLocalServer>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <cstdio>
#include <cstdlib>

static int readyTrue = 0;
static int commits = 0;
static int directLaunches = 0;
static ApplicationsClient *stub = nullptr;
struct ApplicationsClient::Transport {};
ApplicationsClient::ApplicationsClient(QObject *parent) : QObject(parent), m_transport(new Transport)
{ stub=this; QTimer::singleShot(0,this,[this]{ emit serviceChanged(true); }); }
ApplicationsClient::~ApplicationsClient() = default;
void ApplicationsClient::call(const QString &method, const QVariantList &arguments, Completion done)
{
    if (method == "SetSessionReady" && arguments.value(0).toBool()) ++readyTrue;
    if (method == "CommitLaunch") ++commits;
    const QVariantList result = method == "SetSessionReady" ? QVariantList{true} : QVariantList{};
    QTimer::singleShot(0,this,[done,result]{ done(result,{}); });
}
void ApplicationsClient::listApplications(Completion done)
{
    const QVariantList rows{
        QVariantMap{{"appId","com.openwave.settings"},{"name","Settings"},{"launchable",true}},
        QVariantMap{{"appId","com.openwave.shell"},{"launchable",true}},
        QVariantMap{{"appId","org.openwave.linux.tool"},{"name","Tool"},{"launchable",true},{"kind","linux"},{"desktopId","tool.desktop"}},
        QVariantMap{{"appId","org.example.component"},{"launchable",false}},
        QVariantMap{{"appId","org.example.unknown"}},
        QVariantMap{{"appId","org.example.malformed"},{"launchable","true"}}};
    QTimer::singleShot(0,this,[done,rows]{done(QVariantList{QVariant(rows)},{});});
}
void ApplicationsClient::getRunningApplications(Completion done)
{ QTimer::singleShot(0,this,[done]{done(QVariantList{QVariant(QVariantList{})},{});}); }
void ApplicationsClient::getApplicationInfo(const QString &, Completion done) { call("GetApplicationInfo",{},done); }
void ApplicationsClient::launch(const QString &,const QStringList &,Completion done) { ++directLaunches; call("Launch",{},done); }
void ApplicationsClient::activate(const QString &,Completion done) { call("Activate",{},done); }
void ApplicationsClient::terminate(const QString &,Completion done) { call("Terminate",{},done); }
void ApplicationsClient::showApplicationDetails(const QString &,Completion done) { call("ShowApplicationDetails",{},done); }
void ApplicationsClient::uninstallApplication(const QString &,Completion done) { call("UninstallApplication",{},done); }
static void check(bool okay,const char *why) { if (!okay) { std::fprintf(stderr,"%s\n",why); std::exit(1); } }
static void settle()
{
    QElapsedTimer timer; timer.start();
    while (timer.elapsed()<50) { QCoreApplication::processEvents(); QThread::msleep(1); }
}
int main(int argc,char **argv)
{
    QCoreApplication app(argc,argv); QTemporaryDir temporary;
    check(temporary.isValid(),"temporary profile");
    qputenv("XDG_CONFIG_HOME",temporary.path().toUtf8());
    qputenv("XDG_RUNTIME_DIR",temporary.path().toUtf8());
    qunsetenv("OPENWAVE_SESSION_USER");
    qputenv("HOME",temporary.path().toUtf8());
    const QString applications = temporary.path()+"/.local/share/applications";
    check(QDir().mkpath(applications),"user application directory");
    QFile entry(applications+"/com.openwave.settings.desktop");
    check(entry.open(QIODevice::WriteOnly),"user desktop entry");
    entry.write("[Desktop Entry]\nType=Application\nName=Settings Entry\nExec=" OCEAN_LAUNCH_PROGRAM " com.openwave.settings\n");
    entry.close();
    QFile tool(applications+"/tool.desktop");
    check(tool.open(QIODevice::WriteOnly),"ordinary desktop entry");
    tool.write("[Desktop Entry]\nType=Application\nName=Tool\nExec=/bin/sh -c id\n");
    tool.close();
    AppController controller;
    settle();
    check(controller.installedApps() == QStringList({"com.openwave.settings","org.openwave.linux.tool"}),"Ocean must consume only explicit, valid launchable records");
    QStringList drawn = controller.favoriteApps()+controller.unpinnedApps(); drawn.sort();
    check(drawn == QStringList({"com.openwave.settings","org.openwave.linux.tool"}),"Ocean lists the apps that have desktop entries, ordinary ones included");
    check(controller.appArtwork().value("com.openwave.settings").toStringList().value(0) == "Settings Entry","the entry names the app");
    int external = 0;
    QObject::connect(&controller,&AppController::externalLaunchRequested,[&external]{ ++external; });
    controller.launch("com.openwave.settings"); settle();
    emit stub->launchRequested("ticket-own","com.openwave.settings",{}); settle();
    check(commits==1 && external==0 && directLaunches==0,"a launch Ocean started through its entry is committed at once");
    emit stub->launchRequested("ticket-other","com.openwave.settings",{}); settle();
    check(commits==1 && external==1,"a launch started elsewhere still goes through the visual handoff");
    controller.launch("org.openwave.linux.tool"); settle();
    emit stub->launchRequested("ticket-tool","org.openwave.linux.tool",{}); settle();
    check(commits==2 && external==1 && directLaunches==0,"an ordinary entry is launched through openwave-launch too");
    controller.setSessionReady(true); settle();
    check(readyTrue==0,"compositor creation alone must not announce readiness");
    controller.setGraphicsReady(true); settle();
    check(readyTrue==0 && controller.sessionState()=="failed","missing socket must fail closed");
    controller.setGraphicsReady(false); settle();
    QLocalServer socket; check(socket.listen(temporary.path()+"/wayland-0"),"create owned compositor socket");
    controller.setGraphicsReady(true); settle();
    check(readyTrue==1 && controller.sessionState()=="session-ready","owned socket, compositor and rendered frame must complete readiness");
    for (int i=0;i<10;++i) controller.setGraphicsReady(true);
    settle(); check(readyTrue==1,"each rendered frame must not repeat the readiness RPC");
    controller.setSessionReady(false); settle();
    check(controller.sessionState()=="initializing","compositor invalidation must revoke readiness");
    std::puts("PASS actual Ocean controller: metadata consumption, graphics/socket gates, handshake and invalidation");
}
