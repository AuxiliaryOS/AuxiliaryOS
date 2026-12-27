/* SPDX-License-Identifier: LGPL-3.0-or-later */
// what vhdmap checks in itself: its VHDX parser and which files it finds
#include<signal.h>
#include<stdbool.h>
#include<stdio.h>
#include<unistd.h>
#include<sys/wait.h>

extern void ktest_check(bool ok,const char*what);

void test_vhdmap(void){
#ifdef AUXILIARYOS_APP_E2E_TEST
	int status=0;
	pid_t pid=fork(),got=0;
	if(!pid){
		char*argv[]={"/bin/vhdmap","--selftest",NULL};
		execv(argv[0],argv);
		_exit(127);
	}
	for(unsigned i=0;pid>0&&i<3000&&!(got=waitpid(pid,&status,WNOHANG));i++)usleep(10000);
	if(pid>0&&!got){
		kill(pid,SIGKILL);
		waitpid(pid,&status,0);
	}
	bool ok=pid>0&&got==pid&&WIFEXITED(status)&&!WEXITSTATUS(status);
	if(!ok)printf("  vhdmap --selftest: pid %d, waited %d, status %#x\n",(int)pid,(int)got,(unsigned)status);
	ktest_check(ok,"vhdmap: its selftests pass");
#else
	printf("  skip: vhdmap has its selftests only with TEST_FIXTURES=1\n");
#endif
}
