#include "SchedulerDispatchGuard.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>
#include <stdexcept>
#include <limits>

namespace {
int64_t clock_ns()
{
    timespec t{};
    if (clock_gettime(CLOCK_BOOTTIME, &t) != 0) return -1;
    return int64_t(t.tv_sec)*1000000000LL+t.tv_nsec;
}
std::string read_small(const char* path, size_t limit)
{
    std::ifstream in(path);
    if (!in) throw std::runtime_error("missing native identity");
    std::string value((std::istreambuf_iterator<char>(in)), {});
    if (value.empty() || value.size()>limit) throw std::runtime_error("invalid native identity");
    while (!value.empty() && (value.back()=='\n' || value.back()=='\r')) value.pop_back();
    return value;
}
std::string start_ticks()
{
    auto raw=read_small("/proc/self/stat",8192);
    auto end=raw.rfind(')');
    if (end==std::string::npos) throw std::runtime_error("invalid process identity");
    std::istringstream fields(raw.substr(end+2));
    std::string value;
    for (int i=0;i<=19;++i) if (!(fields>>value)) throw std::runtime_error("short process identity");
    for (auto c:value) if (c<'0'||c>'9') throw std::runtime_error("invalid process start ticks");
    return value;
}
bool same(const struct stat& a,const struct stat& b)
{
    return a.st_dev==b.st_dev&&a.st_ino==b.st_ino&&a.st_uid==b.st_uid&&a.st_gid==b.st_gid&&a.st_mode==b.st_mode;
}
bool wait_fd(int fd,short events,int64_t until)
{
    for (;;)
    {
        auto now=clock_ns();
        if (now<0||now>=until) return false;
        int ms=int((until-now+999999)/1000000);
        pollfd p{fd,events,0};
        int rc=poll(&p,1,ms);
        if (rc<0&&errno==EINTR) continue;
        return rc==1&&(p.revents&events)&&!(p.revents&(POLLERR|POLLNVAL));
    }
}
}
SchedulerDispatchGuard::~SchedulerDispatchGuard()
{
    if (admitted && !api_started) { try { cancel(); } catch (...) {} }
    if(fd>=0) close(fd);
}
std::string SchedulerDispatchGuard::quote(const std::string& value)
{
    if(value.size()>32768) throw std::runtime_error("oversized dispatch field");
    std::ostringstream out;out<<'"';
    for(unsigned char c:value)
    {
        if(c=='"'||c=='\\') out<<'\\'<<c;
        else if(c<0x20) out<<"\\u"<<std::hex<<std::setw(4)<<std::setfill('0')<<int(c)<<std::dec;
        else out<<c;
    }
    out<<'"';return out.str();
}
bool SchedulerDispatchGuard::packet(const std::string& request,std::string& response,int64_t until)
{
    if(fd<0||request.empty()||request.size()>131072||!wait_fd(fd,POLLOUT,until)) return false;
    auto n=send(fd,request.data(),request.size(),MSG_NOSIGNAL|MSG_DONTWAIT);
    if(n!=ssize_t(request.size())||!wait_fd(fd,POLLIN,until)) return false;
    char buffer[256];auto count=recv(fd,buffer,sizeof(buffer),MSG_DONTWAIT|MSG_TRUNC);
    if(count<=0||count>=ssize_t(sizeof(buffer))) return false;
    response.assign(buffer,count);
    const auto completed=clock_ns();
    return completed>=0 && completed<until;
}
void SchedulerDispatchGuard::cancel()
{
    if(original_request.empty() || !connect_guard()) return;
    std::string ignored;
    const auto now=clock_ns();
    if(now<0) return;
    packet("{\"mode\":\"finish\",\"request\":"+original_request+
           ",\"outcome\":{\"mode\":\"cancelled\",\"nonce\":"+quote(nonce)+"}}",
           ignored,now+1000000000LL);
}
bool SchedulerDispatchGuard::connect_guard()
{
    try
    {
        std::vector<int> held;
        struct Close {std::vector<int>& fds;~Close(){for(int f:fds)close(f);}} close_dirs{held};
        int root=open("/run",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if(root<0) return false;
        held.push_back(root);
        struct stat r{},d{},s{},after{};
        if(fstat(root,&r)||r.st_uid!=0||(r.st_mode&0022)) return false;
        int dir=openat(root,"layersentry-hostenroll-dispatch",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if(dir<0) return false;
        held.push_back(dir);
        if(fstat(dir,&d)||d.st_uid!=0||(d.st_mode&0022)) return false;
        if(fstatat(dir,"guard.sock",&s,AT_SYMLINK_NOFOLLOW)||!S_ISSOCK(s.st_mode)||s.st_uid!=0
           ||(s.st_mode&0777)!=0660||s.st_nlink!=1) return false;
        if(fd>=0) {close(fd);fd=-1;}
        fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
        if(fd<0) return false;
        sockaddr_un address{};address.sun_family=AF_UNIX;
        std::strcpy(address.sun_path,socket_path);
        if(connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))!=0) return false;
        ucred peer{};socklen_t size=sizeof(peer);
        if(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&peer,&size)||size!=sizeof(peer)||peer.uid!=0||peer.pid<=0) return false;
        const auto peer_dir="/proc/"+std::to_string(peer.pid);
        if(read_small((peer_dir+"/cgroup").c_str(),4096)!=
           "0::/system.slice/layersentry-hostenroll-activation-guardian.service") return false;
        const std::string expected_argv=std::string("/usr/bin/python3")+std::string(1,char(0))+"/usr/libexec/layersentry/hostenroll/activation_transaction.py"+std::string(1,char(0))+"--guardian"+std::string(1,char(0));
        if(read_small((peer_dir+"/cmdline").c_str(),1024)!=expected_argv) return false;
        if(fstatat(dir,"guard.sock",&after,AT_SYMLINK_NOFOLLOW)||!same(s,after)) return false;
        if(fstatat(root,"layersentry-hostenroll-dispatch",&after,AT_SYMLINK_NOFOLLOW)||!same(d,after)) return false;
        if(stat("/run",&after)||!same(r,after)) return false;
        return true;
    }
    catch(...) {return false;}
}
bool SchedulerDispatchGuard::admit(const std::string& action)
{
    if(!required) return true;
    if(attempted) {refused=true;return false;}
    attempted=true;refused=true;
    try
    {
        auto now=clock_ns();if(now<0) return false;
        deadline=now+500000000LL; // identical suspend-aware clock on both peers
        unsigned char random[16];
        if(getrandom(random,sizeof(random),GRND_NONBLOCK)!=ssize_t(sizeof(random))) return false;
        std::ostringstream hex;
        for(auto c:random) hex<<std::hex<<std::setw(2)<<std::setfill('0')<<int(c);
        nonce=hex.str();
        if(!connect_guard()) return false;
        std::string boot=read_small("/proc/sys/kernel/random/boot_id",64);
        if(boot.size()!=36) return false;
        std::string request="{\"schema\":"+quote(protocol)+",\"mode\":\"admit\",\"nonce\":"+quote(nonce)
            +",\"boot_id\":"+quote(boot)+",\"pid\":"+std::to_string(getpid())
            +",\"start_ticks\":"+quote(start_ticks())+",\"deadline_boottime_ns\":"+std::to_string(deadline)
            +",\"action\":"+action+"}";
        original_request=request;
        std::string response;
        if(!packet(request,response,deadline)) {cancel();return false;}
        if(response!="ALLOW "+nonce+"\n") {cancel();return false;}
        // This is API admission, not the later VMM/TM asynchronous enqueue.
        // The durable native receipt preserves this acceptance across abort/crash.
        const auto acceptance=clock_ns();
        if(acceptance<0 || acceptance>=deadline) {cancel();return false;}
        admitted=true;refused=false;return true;
    }
    catch(...) {if(!original_request.empty()) cancel();return false;}
}
void SchedulerDispatchGuard::complete(int result)
{
    if(!required||!admitted) return;
    std::string response;
    const auto now=clock_ns();
    if(now>=0 && connect_guard())
    {
        // Reconnection supports a guardian restart or a slow API operation.
        // A result never grants a fresh action and remains exact-nonce bound.
        packet("{\"mode\":\"finish\",\"request\":"+original_request+
               ",\"outcome\":{\"mode\":\"returned\",\"nonce\":"+quote(nonce)+
               ",\"native_result\":"+std::to_string(result)+"}}",
               response,now+1000000000LL);
    }
    admitted=false;
}
