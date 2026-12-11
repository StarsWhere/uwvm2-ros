#include "../../src/uwvm2/uwvm/scenario_start_gate.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
namespace gate=uwvm2::uwvm::scenario_start_gate;
static bool token(char const* bytes)
{
    int pipefd[2];assert(::pipe(pipefd)==0);
    auto length=std::strlen(bytes);assert(::write(pipefd[1],bytes,length)==static_cast<ssize_t>(length));
    ::close(pipefd[1]);return gate::await(pipefd[0]);
}
int main()
{
    assert(token("G"));assert(!token(""));assert(!token("X"));assert(!token("GG"));
    int p[2];assert(::pipe(p)==0);assert(!gate::await(p[1]));::close(p[1]);::close(p[0]);
    char a[]="vm",b[]="--scenario-start-fd",c[]="2",d[]="--run";char* bad[]{a,b,c,d,nullptr};int n=4;
    assert(!gate::consume(n,bad));
    char* ordinary[]{a,d,nullptr};n=2;
    assert(gate::consume(n,ordinary)&&n==2);
    errno=0;assert(::syscall(SYS_execve,"/wros-nonexistent",nullptr,nullptr)==-1&&errno==ENOENT);
    if(::prctl(PR_GET_NO_NEW_PRIVS,0,0,0,0)==0)
    {
        assert(::pipe(p)==0);assert(::write(p[1],"G",1)==1);::close(p[1]);
        char number[24];std::snprintf(number,sizeof(number),"%d",p[0]);char* unsecured[]{a,b,number,d,nullptr};n=4;
        assert(!gate::consume(n,unsecured));
    }
    assert(::prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)==0);
    assert(::pipe(p)==0);assert(::write(p[1],"G",1)==1);::close(p[1]);
    char number[24];std::snprintf(number,sizeof(number),"%d",p[0]);char* good[]{a,b,number,d,nullptr};n=4;
    assert(gate::consume(n,good)&&n==2&&std::strcmp(good[1],"--run")==0&&good[2]==nullptr);
    assert(::fcntl(p[0],F_GETFD)==-1);
    // A missing target would normally fail with ENOENT; EPERM proves the
    // new inherited filter stopped exec before filesystem lookup.
    errno=0;assert(::syscall(SYS_execve,"/wros-nonexistent",nullptr,nullptr)==-1&&errno==EPERM);
    errno=0;assert(::syscall(SYS_execveat,AT_FDCWD,"/wros-nonexistent",nullptr,nullptr,0)==-1&&errno==EPERM);
    errno=0;assert(::syscall(SYS_setns,-1,0)==-1&&errno==EPERM);
    errno=0;assert(::syscall(SYS_unshare,0)==-1&&errno==EPERM);
    std::puts("PASS scenario start gate and inherited execution barrier");
}
