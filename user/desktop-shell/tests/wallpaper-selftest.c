/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"../wallpaper.h"
#include<gui/live-wallpaper-protocol.h>
#include<gui/shell-prefs.h>
#include<errno.h>
#include<fcntl.h>
#include<pthread.h>
#include<sys/mman.h>
#include<sys/stat.h>
#include<stdio.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>

static unsigned failures;

static void check(bool valid,const char*message){
	if(valid)return;
	failures++;
	fprintf(stderr,"FAIL: %s\n",message);
}

static int write_text(const char*path,const char*text){
	int fd;
	size_t length=strlen(text);
	if((fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644))<0)return -1;
	if(write(fd,text,length)!=(ssize_t)length){
		(void)close(fd);
		return -1;
	}
	return close(fd);
}

static int make_dir(const char*path){
	return mkdir(path,0755)<0&&errno!=EEXIST?-1:0;
}

typedef struct fake_renderer {
	int bus;
	int render;
	int release;
	int fd;
	void*map;
	size_t size;
	volatile bool stop;
	pthread_t thread;
}fake_renderer;

static int fake_number(ipcbus_view value,const char*key,int64_t*out){
	return ipcbus_view_int(ipcbus_view_get(value,key),out)&&*out>=0?0:-1;
}

static int32_t fake_render(int bus,ipcbus_call*call,
	const ipcbus_message*message,void*opaque){
	fake_renderer*fake=opaque;
	ipcbus_writer writer;
	int64_t width,height,sequence;
	size_t size;
	(void)bus;
	if(fake_number(message->value,"width",&width)||
		fake_number(message->value,"height",&height)||
		fake_number(message->value,"sequence",&sequence)||
		width<1||height<1||width>1024||height>1024)return -EINVAL;
	size=(size_t)width*(size_t)height*4U;
	if(fake->map){munmap(fake->map,fake->size);close(fake->fd);fake->map=NULL;}
	fake->fd=ipcbus_shm_create("wallpaper-test",size,&fake->map);
	if(fake->fd<0)return -errno;
	fake->size=size;
	for(size_t i=0;i<size;i+=4){
		uint8_t*p=(uint8_t*)fake->map+i;
		p[0]=0x11;p[1]=0x22;p[2]=0x33;p[3]=0xff;
	}
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"sequence");ipcbus_write_int(&writer,sequence);
	ipcbus_write_key(&writer,"width");ipcbus_write_int(&writer,width);
	ipcbus_write_key(&writer,"height");ipcbus_write_int(&writer,height);
	ipcbus_write_key(&writer,"stride");ipcbus_write_int(&writer,width*4);
	ipcbus_write_key(&writer,"bytes");ipcbus_write_int(&writer,(int64_t)size);
	ipcbus_write_key(&writer,"pixels");ipcbus_write_shm(&writer,fake->fd,0,size,false);
	ipcbus_write_map_end(&writer);
	if(writer.error||ipcbus_reply_writer(call,0,&writer)<0){
		ipcbus_writer_fini(&writer);return -errno;
	}
	ipcbus_writer_fini(&writer);
	return 0;
}

static int32_t fake_release(int bus,ipcbus_call*call,
	const ipcbus_message*message,void*opaque){
	fake_renderer*fake=opaque;
	(void)bus;(void)message;
	if(fake->map){munmap(fake->map,fake->size);close(fake->fd);fake->map=NULL;fake->size=0;fake->fd=-1;}
	return ipcbus_reply(call,0,NULL)<0?-errno:0;
}

static void*fake_loop(void*opaque){
	fake_renderer*fake=opaque;
	while(!fake->stop)if(ipcbus_poll(fake->bus,20)<0&&errno!=EINTR)break;
	return NULL;
}

static int fake_start(fake_renderer*fake){
	memset(fake,0,sizeof(*fake));fake->bus=fake->fd=-1;
	if((fake->bus=ipcbus_create())<0||
		(fake->render=ipcbus_create_method(fake->bus,LIVE_WALLPAPER_BUS_PATH,
			"Render",fake_render,fake))<0||
		(fake->release=ipcbus_create_method(fake->bus,LIVE_WALLPAPER_BUS_PATH,
			"Release",fake_release,fake))<0||pthread_create(&fake->thread,NULL,fake_loop,fake)){
		if(fake->bus>=0)ipcbus_destroy(fake->bus);
		return -1;
	}
	return 0;
}

static void fake_stop(fake_renderer*fake){
	if(!fake)return;
	fake->stop=true;
	if(fake->bus>=0)pthread_join(fake->thread,NULL);
	if(fake->map)munmap(fake->map,fake->size);
	if(fake->fd>=0)close(fake->fd);
	if(fake->bus>=0)ipcbus_destroy(fake->bus);
}

static uint32_t slow_glow(uint32_t x,uint32_t y,uint32_t cx,uint32_t cy,uint32_t radius){
	int64_t dx=(int64_t)x-cx,dy=(int64_t)y-cy;
	uint64_t distance=(uint64_t)(dx*dx+dy*dy),squared=(uint64_t)radius*radius;
	return !radius||distance>=squared?0:(uint32_t)(((squared-distance)<<8)/squared);
}

static uint32_t slow_mix(uint32_t a,uint32_t b,uint32_t t){
	return (a*(256U-t)+b*t)>>8;
}

/*
 * All rows of a small wallpaper. Of a large one, as that is slow, some and those
 * where something changes: the edges, the middle, and where a glow is brightest
 * and ends, each with the rows next to it.
 */
static bool wallpaper_row_checked(uint32_t y,uint32_t height,uint32_t radius){
	const int64_t first=height/3U,second=height*2U/3U;
	const int64_t rows[]={
		0,height/2U,(int64_t)height-1,first,first-radius,first+radius,second,second-radius,second+radius,
	};
	if(height<=512U||!(y%61U))return true;
	for(size_t index=0;index<sizeof(rows)/sizeof(rows[0]);index++)
		if((int64_t)y>=rows[index]-1&&(int64_t)y<=rows[index]+1)return true;
	return false;
}

/* Aurora as it is defined, one pixel at a time. */
static bool wallpaper_exact(uint32_t width,uint32_t height){
	static const uint32_t top[]={33,24,18},bottom[]={56,40,29},glow_a[]={125,100,24},glow_b[]={126,53,65};
	const lv_image_dsc_t*image=shell_wallpaper_image(
		SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_THEME_DARK,width,height
	);
	uint32_t radius=(width>height?width:height)/2U;
	if(!image)return false;
	for(uint32_t y=0;y<height;y++)for(uint32_t x=0;x<width&&wallpaper_row_checked(y,height,radius);x++){
		const uint8_t*pixel=image->data+(size_t)y*image->header.stride+(size_t)x*4U;
		uint32_t across=width>1?(x<<8)/(width-1U):0,down=height>1?(y<<8)/(height-1U):0;
		uint32_t first=slow_glow(x,y,width/5U,height/3U,radius);
		uint32_t second=slow_glow(x,y,width*4U/5U,height*2U/3U,radius);
		for(unsigned channel=0;channel<3;channel++){
			uint32_t color=slow_mix(top[channel],bottom[channel],down);
			color=slow_mix(color,glow_b[channel],across/12U);
			color=slow_mix(color,glow_a[channel],first/3U);
			if(pixel[channel]!=slow_mix(color,glow_b[channel],second/4U)){
				printf("  %ux%u differs at %u,%u\n",width,height,x,y);
				return false;
			}
		}
		if(pixel[3]!=UINT8_MAX)return false;
	}
	return true;
}

int main(void){
	shell_prefs service_prefs;
	ipcbus_message message={0};
	int state_watch=11,events_watch=12;
	bool wallpaper_due=false,ui_open=true;
	const lv_image_dsc_t*first=shell_wallpaper_image(
		SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_THEME_DARK,3840,2160
	);
	const lv_image_dsc_t*again;
	shell_prefs_init(&service_prefs);
	service_prefs.mode=SHELL_PREFS_MODE_MOBILE;
	check(shell_wallpaper_apply_service_state(
		&service_prefs,false,SHELL_PREFS_WALLPAPER_DUSK
	)==0&&service_prefs.wallpaper==SHELL_PREFS_WALLPAPER_DUSK&&
		service_prefs.mode==SHELL_PREFS_MODE_MOBILE&&ui_open,
		"wallpaper-only refresh preserves open UI state and wider prefs");
	check(shell_wallpaper_apply_service_state(
		&service_prefs,false,SHELL_PREFS_WALLPAPER_LIVE
	)==0&&service_prefs.wallpaper==SHELL_PREFS_WALLPAPER_LIVE,
		"the live preset is accepted without changing other preferences");
	for(uint32_t type=IPCBUS_MSG_EVENT;type<=IPCBUS_MSG_HANGUP;type++){
		message.type=type;shell_wallpaper_event_handle(&state_watch,&events_watch,
			&wallpaper_due,&message);
	}
	check(wallpaper_due&&state_watch==-1&&events_watch==-1,
		"wallpaper events and HANGUP mark refresh and close stale watches");
	check(
		first&&first->header.w==3840&&first->header.h==2160&&
		first->header.stride==15360&&first->data_size==3840U*2160U*4U&&first->data,
		"4K wallpaper rendering preserves the output resolution"
	);
	again=shell_wallpaper_image(
		SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_THEME_DARK,3840,2160
	);
	check(first&&again==first&&again->data==first->data,
		"an unchanged output reuses the rendered wallpaper");
	check(
		!shell_wallpaper_image(
			SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_THEME_DARK,32768,1
		),
		"wallpaper widths whose ARGB8888 stride exceeds the LVGL ABI are rejected"
	);
	{
		const lv_image_dsc_t*automatic=shell_wallpaper_image(
			SHELL_PREFS_WALLPAPER_AUTO,SHELL_PREFS_THEME_DARK,1024,768
		);
		check(
			automatic&&automatic->header.cf==LV_COLOR_FORMAT_XRGB8888&&
			automatic->header.w==1024&&automatic->header.h==768,
			"automatic dark wallpaper renders the restrained Aurora surface, opaque"
		);
	}
	check(
		!shell_wallpaper_image(
			SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_THEME_DARK,1,UINT16_MAX+1U
		),
		"wallpaper heights outside the LVGL ABI are rejected"
	);
	{
		const lv_image_dsc_t*image=shell_wallpaper_image(SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_THEME_DARK,1904,300);
		check(image&&image->header.stride==7680&&image->data_size==7680U*300U,
			"its rows lie as the 2D engine reads them, which needs no copy then");
	}
	check(wallpaper_exact(1,1)&&wallpaper_exact(2,300)&&wallpaper_exact(200,3)&&
		wallpaper_exact(257,256)&&wallpaper_exact(1080,2400)&&wallpaper_exact(2560,1600),
		"the wallpaper is drawn as it is defined, whatever way it is worked out");
	check(!shell_wallpaper_power_save(false,false,1)&&
		!shell_wallpaper_power_save(true,true,1)&&
		!shell_wallpaper_power_save(true,false,21)&&
		shell_wallpaper_power_save(true,false,20),
		"live wallpaper power saving only pauses for an unplugged low battery");
	check(!shell_wallpaper_image_at(
		SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,0,false
	)&&shell_wallpaper_resource_bytes()==0,
		"the shell never renders live pixels inline when the isolated renderer is absent");
	{
		uint32_t dark=0,bright=0;
		static const shell_prefs_wallpaper kinds[]={SHELL_PREFS_WALLPAPER_AURORA,SHELL_PREFS_WALLPAPER_MIST};
		for(unsigned kind=0;kind<2U;kind++){
			const lv_image_dsc_t*source=shell_wallpaper_image(kinds[kind],SHELL_PREFS_THEME_DARK,90,161);
			lv_image_dsc_t*backdrop=shell_wallpaper_backdrop(source);
			uint32_t peak=0;
			check(backdrop&&backdrop->header.w==23&&backdrop->header.h==41&&backdrop->header.stride==92&&
				backdrop->data_size==92U*41U&&backdrop->data!=source->data,
				"a backdrop is a small copy of its own");
			for(size_t offset=0;backdrop&&offset<backdrop->data_size;offset+=4U)
				for(unsigned channel=0;channel<3U;channel++)
					if(backdrop->data[offset+channel]>peak)peak=backdrop->data[offset+channel];
			if(kind)bright=peak;
			else dark=peak;
			free(backdrop);
		}
		check(dark>=32U,"the dark wallpaper is still seen behind the lock screen");
		check(bright>dark&&bright<=128U,"a bright one goes down until light text reads on it");
		errno=0;
		check(!shell_wallpaper_backdrop(NULL)&&errno==EINVAL,"no wallpaper gives no backdrop");
	}
	shell_wallpaper_release();
	{
		/* A screen turned back finds its picture as it was, without drawing it. */
		const shell_prefs_wallpaper aurora=SHELL_PREFS_WALLPAPER_AURORA;
		const shell_prefs_theme dark=SHELL_PREFS_THEME_DARK;
		const lv_image_dsc_t*image;
		const void*wide=NULL,*tall=NULL;
		shell_wallpaper_release();
		check(!shell_wallpaper_turn(aurora,dark,64,40)&&(image=shell_wallpaper_image(aurora,dark,64,40))&&
			image->header.w==64&&(wide=image->data)&&wallpaper_exact(64,40),"a first picture is drawn");
		check(!shell_wallpaper_turn(aurora,dark,40,64)&&(image=shell_wallpaper_image(aurora,dark,40,64))&&
			image->header.w==40&&(tall=image->data)&&tall!=wide&&shell_wallpaper_pixels(true)==wide,
			"that of the turned screen is another, and the first is kept");
		if(wide)((uint8_t*)(uintptr_t)wide)[0]^=0xffU;
		check(!shell_wallpaper_turn(aurora,dark,64,40)&&(image=shell_wallpaper_image(aurora,dark,64,40))&&
			image->data==wide&&image->header.w==64&&((const uint8_t*)wide)[0]!=((const uint8_t*)tall)[0]&&
			shell_wallpaper_pixels(true)==tall,"turned back it is there without being drawn");
		check(shell_wallpaper_turn(SHELL_PREFS_WALLPAPER_MIST,dark,64,40)==wide&&
			shell_wallpaper_turn(SHELL_PREFS_WALLPAPER_MIST,dark,40,64)==tall,
			"another wallpaper is drawn over them, which is told");
		check(shell_wallpaper_turn(aurora,dark,50,50)!=NULL&&shell_wallpaper_image(aurora,dark,50,50)&&
			wallpaper_exact(50,50),"and so is one of a third size");
		shell_wallpaper_release();
		check(!shell_wallpaper_pixels(false)&&!shell_wallpaper_pixels(true),"a release lets go of both");
	}
	{
		/* The limit is on both pictures together, and is met exactly. */
		const shell_prefs_wallpaper aurora=SHELL_PREFS_WALLPAPER_AURORA;
		const shell_prefs_theme dark=SHELL_PREFS_THEME_DARK;
		const size_t one=2048U*1920U*4U;
		check(shell_wallpaper_keeps(2048,1920,one)&&!shell_wallpaper_keeps(2048,1920,one-1U),
			"a first picture is measured alone");
		check(!shell_wallpaper_turn(aurora,dark,2048,1920)&&shell_wallpaper_image(aurora,dark,2048,1920)&&
			!shell_wallpaper_keeps(1920,2048,2U*one-1U)&&shell_wallpaper_keeps(1920,2048,2U*one),
			"the second counts with the one it sets aside");
		check(!shell_wallpaper_turn(aurora,dark,1920,2048)&&shell_wallpaper_image(aurora,dark,1920,2048)&&
			shell_wallpaper_resource_bytes()==2U*one&&!shell_wallpaper_keeps(1920,2048,2U*one-1U)&&
			shell_wallpaper_keeps(1920,2048,2U*one)&&shell_wallpaper_keeps(2048,1920,2U*one),
			"and what is kept is what was counted");
		shell_wallpaper_release();
		check(!shell_wallpaper_limit("MemTotal: 8000000 kB\nMemFree: 10 kB\nMemAvailable: 999999 kB\n")&&
			shell_wallpaper_limit("MemTotal: 8000000 kB\nMemFree: 10 kB\nMemAvailable: 1000000 kB\n")==
				SHELL_WALLPAPER_KEEP_BYTES,
			"with less than an eighth of the memory available none is kept");
		check(shell_wallpaper_limit("MemTotal: 2097152 kB\nMemFree: 10 kB\nMemAvailable: 1048576 kB\n")==32U<<20&&
			shell_wallpaper_limit("MemTotal: 3145728 kB\nMemFree: 10 kB\nMemAvailable: 1048576 kB\n")==
				SHELL_WALLPAPER_KEEP_BYTES,
			"a machine with less than 3 GiB keeps no more than a 64th of it");
		check(shell_wallpaper_limit("MemTotal: 8000 kB\n")==SHELL_WALLPAPER_KEEP_BYTES&&
			shell_wallpaper_limit("")==SHELL_WALLPAPER_KEEP_BYTES&&
			shell_wallpaper_limit(NULL)==SHELL_WALLPAPER_KEEP_BYTES,"what cannot be read is no limit of its own");
	}
	check(shell_wallpaper_resource_bytes()==0,
		"renderer teardown releases the wallpaper CPU backing");
	{
		fake_renderer fake;
		const lv_image_dsc_t*live;
		uint8_t previous_pixel;
		check(!fake_start(&fake),"a renderer service fixture starts on its own bus");
		live=shell_wallpaper_image_at(
			SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,100,false
		);
		check(live&&live->data&&live->data_size==320U*180U*4U&&
			shell_wallpaper_resource_bytes()>0,
			"the shell receives a nonzero frame from the isolated renderer");
		check(!shell_wallpaper_image_at(
			SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,101,true
		)&&shell_wallpaper_resource_bytes()==0,
			"power pause tears down a live frame's CPU backing");
		shell_wallpaper_release();
		check(shell_wallpaper_resource_bytes()==0&&fake.map==NULL,
			"live wallpaper teardown remains idempotent after power pause");
		fake_stop(&fake);
		check(!fake_start(&fake),"a renderer can be restarted for recovery testing");
		live=shell_wallpaper_image_at(
			SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,200,false
		);
		check(live&&live->data&&shell_wallpaper_resource_bytes()>0,
			"a restarted renderer publishes another live frame");
		previous_pixel=live->data[0];
		fake_stop(&fake);
		{
			const lv_image_dsc_t*held=shell_wallpaper_image_at(
				SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,201,false
			);
			check(held&&held->data&&held->data_size==320U*180U*4U&&
				shell_wallpaper_resource_bytes()>0&&held->data[0]==previous_pixel,
				"a transient renderer failure keeps the last successful frame");
			held=shell_wallpaper_image_at(
				SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,202,false
			);
			held=shell_wallpaper_image_at(
				SHELL_PREFS_WALLPAPER_LIVE,SHELL_PREFS_THEME_DARK,320,180,203,false
			);
			check(held&&held->data&&held->data[0]!=previous_pixel,
				"repeated renderer failures fall back to a static wallpaper");
		}
		shell_wallpaper_release();
	}
	{
		ipcbus_writer power;
		const void*data;
		size_t length;
		/* Power is the bare answer, not the map State has it in. */
		ipcbus_writer_init(&power,NULL,0);
		ipcbus_write_bool(&power,true);
		check(!ipcbus_writer_finish(&power,&data,&length)&&
			shell_wallpaper_display_power_view(ipcbus_view_root(data,length,NULL)),
			"output power state accepts an explicit on transition");
		ipcbus_writer_fini(&power);
		ipcbus_writer_init(&power,NULL,0);
		ipcbus_write_bool(&power,false);
		check(!ipcbus_writer_finish(&power,&data,&length)&&
			!shell_wallpaper_display_power_view(ipcbus_view_root(data,length,NULL)),
			"output power state rejects an explicit off transition");
		ipcbus_writer_fini(&power);
		ipcbus_writer_init(&power,NULL,0);
		ipcbus_write_map_begin(&power); ipcbus_write_key(&power,"outputs");
		ipcbus_write_array_begin(&power);
		for(int output=0;output<2;output++){
			ipcbus_write_map_begin(&power);
			ipcbus_write_key(&power,"index"); ipcbus_write_int(&power,output);
			ipcbus_write_key(&power,"endpoint"); ipcbus_write_int(&power,output?7:3);
			ipcbus_write_map_end(&power);
		}
		ipcbus_write_array_end(&power); ipcbus_write_map_end(&power);
		check(!ipcbus_writer_finish(&power,&data,&length)&&
			shell_wallpaper_display_id_view(ipcbus_view_root(data,length,NULL),0)==3&&
			shell_wallpaper_display_id_view(ipcbus_view_root(data,length,NULL),1)==7&&
			shell_wallpaper_display_id_view(ipcbus_view_root(data,length,NULL),2)<0,
			"a window output's display is found by its own number");
		ipcbus_writer_fini(&power);
	}
	{
		shell_wallpaper_power_state power={
			.battery_present=true,.charging=false,.percent=80,
			.thermal_throttled=false,.display_on=true,
		};
		shell_wallpaper_runtime runtime={0};
		unsigned actions,draws=0,presents=0,timers=0;
		actions=shell_wallpaper_runtime_step(&runtime,100,&power);
		if(actions&SHELL_WALLPAPER_STEP_DRAW)draws++;
		if(actions&SHELL_WALLPAPER_STEP_PRESENT)presents++;
		if(actions&SHELL_WALLPAPER_STEP_SCHEDULE)timers++;
		check(draws==1&&presents==1&&timers==1&&runtime.next_frame_ms==200,
			"live wallpaper schedules and presents a normal frame");
		actions=shell_wallpaper_runtime_step(&runtime,150,&power);
		check(actions==SHELL_WALLPAPER_STEP_NONE&&draws==1&&presents==1&&timers==1,
			"live wallpaper timer suppresses an early frame");
		power.thermal_throttled=true;
		actions=shell_wallpaper_runtime_step(&runtime,200,&power);
		if(actions&SHELL_WALLPAPER_STEP_DRAW)draws++;
		if(actions&SHELL_WALLPAPER_STEP_PRESENT)presents++;
		if(actions&SHELL_WALLPAPER_STEP_SCHEDULE)timers++;
		check(actions==SHELL_WALLPAPER_STEP_PAUSED&&draws==1&&presents==1&&timers==1&&
			runtime.next_frame_ms==0,
			"thermal throttling stops drawing presentation and timer scheduling");
		power.thermal_throttled=false;
		power.display_on=false;
		actions=shell_wallpaper_runtime_step(&runtime,300,&power);
		check(actions==SHELL_WALLPAPER_STEP_PAUSED&&draws==1&&presents==1&&timers==1&&
			runtime.next_frame_ms==0,
			"display off stops drawing presentation and timer scheduling");
		power.display_on=true;
		actions=shell_wallpaper_runtime_step(&runtime,400,&power);
		if(actions&SHELL_WALLPAPER_STEP_DRAW)draws++;
		if(actions&SHELL_WALLPAPER_STEP_PRESENT)presents++;
		if(actions&SHELL_WALLPAPER_STEP_SCHEDULE)timers++;
		check(draws==2&&presents==2&&timers==2&&runtime.next_frame_ms==500,
			"live wallpaper resumes drawing and timer scheduling after display on");
		power.battery_present=true;
		power.percent=20;
		actions=shell_wallpaper_runtime_step(&runtime,500,&power);
		check(actions==SHELL_WALLPAPER_STEP_PAUSED&&draws==2&&presents==2&&timers==2,
			"low battery remains a negative power gate for drawing and timing");
		shell_wallpaper_runtime_reset(&runtime);
		check(runtime.next_frame_ms==0,
			"switching from live to static clears the stale frame deadline");
	}
	{
		char root[96],path[192];
		int setup=0;
		snprintf(root,sizeof(root),"/tmp/wallpaper-selftest-%ld",(long)getpid());
		setup|=make_dir(root);
		snprintf(path,sizeof(path),"%s/class",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/thermal",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/graphics",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/graphics/fb0",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/backlight",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0",root);
		setup|=make_dir(path);
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0/cur_state",root);
		setup|=write_text(path,"0\n");
		snprintf(path,sizeof(path),"%s/class/graphics/fb0/blank",root);
		setup|=write_text(path,"0\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/brightness",root);
		setup|=write_text(path,"100\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/actual_brightness",root);
		setup|=write_text(path,"100\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/bl_power",root);
		setup|=write_text(path,"0\n");
		check(!setup&& !shell_wallpaper_thermal_throttled(root)&&
			shell_wallpaper_display_on(root),
			"Linux thermal and display fixtures report an active display");
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0/cur_state",root);
		setup|=write_text(path,"1\n");
		check(!setup&&shell_wallpaper_thermal_throttled(root),
			"an active cooling state reports thermal throttling");
		snprintf(path,sizeof(path),"%s/class/graphics/fb0/blank",root);
		setup|=write_text(path,"1\n");
		check(!setup&&!shell_wallpaper_display_on(root),
			"a nonzero framebuffer blank state reports display off");
		snprintf(path,sizeof(path),"%s/class/graphics/fb0/blank",root);
		setup|=write_text(path,"0\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/brightness",root);
		setup|=write_text(path,"0\n");
		check(!setup&&!shell_wallpaper_display_on(root),
			"zero backlight brightness reports display off");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/brightness",root);
		setup|=write_text(path,"100\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/bl_power",root);
		setup|=write_text(path,"4\n");
		check(!setup&&!shell_wallpaper_display_on(root),
			"disabled backlight power reports display off");
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0/cur_state",root);
		setup|=write_text(path,"0\n");
		snprintf(path,sizeof(path),"%s/class/graphics/fb0/blank",root);
		setup|=write_text(path,"0\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/bl_power",root);
		setup|=write_text(path,"0\n");
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/brightness",root);
		setup|=write_text(path,"100\n");
		check(!setup&&!shell_wallpaper_thermal_throttled(root)&&
			shell_wallpaper_display_on(root),
			"thermal and display state readers recover when Linux state clears");
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0/cur_state",root);
		setup|=write_text(path,"invalid\n");
		snprintf(path,sizeof(path),"%s/class/graphics/fb0/blank",root);
		setup|=write_text(path,"invalid\n");
		check(!setup&&!shell_wallpaper_thermal_throttled(root)&&
			shell_wallpaper_display_on(root),
			"malformed optional Linux power state fails open without drawing a false pause");
		check(shell_wallpaper_display_on_bus(-1,0),
			"an unavailable display bus does not pause wallpaper updates");
		snprintf(path,sizeof(path),"%s/class/graphics/fb0/blank",root);
		(void)unlink(path);
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/brightness",root);
		(void)unlink(path);
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/actual_brightness",root);
		(void)unlink(path);
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0/bl_power",root);
		(void)unlink(path);
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0/cur_state",root);
		(void)unlink(path);
		snprintf(path,sizeof(path),"%s/class/graphics/fb0",root);
		(void)rmdir(path);
		snprintf(path,sizeof(path),"%s/class/backlight/backlight0",root);
		(void)rmdir(path);
		snprintf(path,sizeof(path),"%s/class/backlight",root);
		(void)rmdir(path);
		snprintf(path,sizeof(path),"%s/class/thermal/cooling_device0",root);
		(void)rmdir(path);
		snprintf(path,sizeof(path),"%s/class/graphics",root);
		(void)rmdir(path);
		snprintf(path,sizeof(path),"%s/class/thermal",root);
		(void)rmdir(path);
		snprintf(path,sizeof(path),"%s/class",root);
		(void)rmdir(path);
		(void)rmdir(root);
	}
	if(failures)fprintf(stderr,"desktop-shell-wallpaper-selftest: %u failures\n",failures);
	if(failures)return 1;
	puts("desktop-shell-wallpaper-selftest: all checks passed");
	return 0;
}
