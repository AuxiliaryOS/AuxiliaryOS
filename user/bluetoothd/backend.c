/* SPDX-License-Identifier: GPL-2.0-only */
#include"bluetoothd.h"
#include<conf.h>
#include<errno.h>

bool bluetoothd_backend_gone(int error){
	return error==ENOENT||error==ECONNRESET;
}

int bluetoothd_backend_status(int client,int*error){
	if(conf_secret_status(client,error)<0){
		int saved=errno?:EIO;
		/* nobody answers while confd restarts, and its next one has no store open yet */
		if(bluetoothd_backend_gone(saved)){
			*error=ENOKEY;
			return 0;
		}
		*error=saved;
		return -1;
	}
	return 0;
}

bool bluetoothd_backend_pending(int error){
	return error==ENOKEY;
}
