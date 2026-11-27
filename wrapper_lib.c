#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <signal.h>

#define BUFF_SIZE (65536)
#define RSYNC_WRAPPER_LIB "RSYNC_WRAPPER_LIB"
#define RSYNC_WRAPPER_LIB_CONNECT_STR "RSYNC_WRAPPER_LIB_CONNECT_STR"

typedef void rsync_proxy_t;

typedef rsync_proxy_t* (*prot_create_rsync_proxy)(char*);
typedef void (*prot_destroy_rsync_proxy)(rsync_proxy_t*);

typedef int (*prot_read_data)(rsync_proxy_t*, char*, int);
typedef int (*prot_write_data)(rsync_proxy_t*, char*, int);
typedef char* (*prot_last_error)(void);

typedef struct _wrapper_api_t
{
	void* lib_handle;
	prot_create_rsync_proxy func_create_rsync_proxy;
	prot_destroy_rsync_proxy func_destroy_rsync_proxy;
	prot_read_data func_read_data;
	prot_write_data func_write_data;
	prot_last_error func_last_error;
} wrapper_api_t;

static wrapper_api_t st_api = {
    .lib_handle = NULL,
    .func_create_rsync_proxy = NULL,
    .func_destroy_rsync_proxy = NULL,
    .func_read_data = NULL,
    .func_write_data = NULL,
    .func_last_error = NULL,
};

typedef struct _wrapper_ctx_t
{
	 rsync_proxy_t* rsync_ctx;
	 pthread_t thread_to_proxy;
	 pthread_t thread_from_proxy;
	 _Atomic bool is_finished;
	 _Atomic bool is_run_to_proxy;
	 _Atomic bool is_run_from_proxy;
	 bool is_created_thread_to_proxy;
	 bool is_created_thread_from_proxy;
	 int fd_in;
	 int fd_out;
} wrapper_ctx_t;

wrapper_ctx_t st_wrapper_ctx = {
    .rsync_ctx = NULL,
    .is_finished = true,
    .is_run_to_proxy = false,
    .is_run_from_proxy = false,
    .is_created_thread_to_proxy = false,
    .is_created_thread_from_proxy = false,
    .fd_in = -1,
    .fd_out = -1,
};

static void unload_wrapper_library(wrapper_api_t* api, const char* err_msg)
{
	if(err_msg) {
		fprintf(stderr, "%s", err_msg);
	}

	if(!api) {
		return;
	}

	if(api->lib_handle) {
		dlclose(api->lib_handle);
		api->lib_handle = NULL;
	}

	api->func_create_rsync_proxy = NULL;
	api->func_destroy_rsync_proxy = NULL;
	api->func_read_data = NULL;
	api->func_write_data = NULL;
	api->func_last_error = NULL;

	return;
}

static bool load_wrapper_library(const char* lib_name, wrapper_api_t* api)
{
	if(!api || !lib_name) {
		fprintf(stderr, "[rsync_wrap_lib] Failed input args for load_wrapper_library\n");
		return false;
	}

	api->lib_handle = dlopen(lib_name, RTLD_LAZY|RTLD_LOCAL);
	if(!api->lib_handle) {
	   fprintf(stderr, "[rsync_wrap_lib] Failed loading lib %s\n", lib_name);
	   unload_wrapper_library(api, NULL);
	   return false;
	}

	api->func_create_rsync_proxy = (prot_create_rsync_proxy)dlsym(api->lib_handle, "create_rsync_proxy");
	if(!api->func_create_rsync_proxy){
		unload_wrapper_library(api, "[rsync_wrap_lib] Failed loading lib function create_rsync_proxy\n");
		return false;
	}

	api->func_destroy_rsync_proxy = (prot_destroy_rsync_proxy)dlsym(api->lib_handle, "destroy_rsync_proxy");
	if(!api->func_destroy_rsync_proxy){
		unload_wrapper_library(api, "[rsync_wrap_lib] Failed loading lib function destroy_rsync_proxy\n");
		return false;
	}

	api->func_read_data = (prot_read_data)dlsym(api->lib_handle, "read_data");
	if(!api->func_read_data){
		unload_wrapper_library(api, "[rsync_wrap_lib] Failed loading lib function read_data\n");
		return false;
	}

	api->func_write_data = (prot_write_data)dlsym(api->lib_handle, "write_data");
	if(!api->func_write_data){
		unload_wrapper_library(api, "[rsync_wrap_lib] Failed loading lib function write_data\n");
		return false;
	}

	api->func_last_error = (prot_last_error)dlsym(api->lib_handle, "rsync_proxy_last_error");
	if(!api->func_last_error){
		unload_wrapper_library(api, "[rsync_wrap_lib] Failed loading lib function rsync_proxy_last_error\n");
		return false;
	}

	return true;
}

static void* read_from_proxy(void* arg) {
	wrapper_ctx_t* ctx = (wrapper_ctx_t*)arg;

	char buff[BUFF_SIZE];
	while (!ctx->is_finished) {
		const int rb = st_api.func_read_data(ctx->rsync_ctx, buff, BUFF_SIZE);
		if (rb > 0) {
			int total_wb = 0;
			while(total_wb < rb && !ctx->is_finished) {
				const int wb = write(ctx->fd_out, buff + total_wb, rb - total_wb);
				if(wb == -1 && errno == EINTR) {
					fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Got EINTR from rsync, retrying\n");
					continue;
				} else if (wb < 0) {
					fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Cannot write to rsync, errno: %i (%s)\n", errno, strerror(errno));
					break;
				} else if (wb == 0) {
					fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Empty write, ending.\n");
					break;
				}
				total_wb += wb;
			}

			if(total_wb != rb) {
				fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Does not write all data stream, req: %i, wb:%i\n", rb, total_wb);
				break;
			}
		} else if(rb == 0) {
			printf("[rsync_wrap_lib::read_from_proxy] Empty read from proxy.\n");
			break;
		} else if(rb == -1 && errno == EINTR) {
			fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Got EINTR from proxy, retrying\n");
			continue;
		} else {
			fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Cannot read from proxy errno:%i (%s, %s) rb:%i\n", errno, strerror(errno), st_api.func_last_error(), rb);
			break;
		}
	}

	close(ctx->fd_out);
	ctx->fd_out = -1;
	ctx->is_run_from_proxy = false;
	fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Read from proxy end\n");
	return NULL;
}

static void* write_to_proxy(void* arg) {
	wrapper_ctx_t* ctx = (wrapper_ctx_t*)arg;

	char buff[BUFF_SIZE];
	while (!ctx->is_finished)
	{
		const int rb = read(ctx->fd_in, buff, BUFF_SIZE);
		if (rb > 0)
		{
			int total_wb = 0;
			while(total_wb < rb && !ctx->is_finished) {
				const int wb = st_api.func_write_data(ctx->rsync_ctx, buff + total_wb, rb - total_wb);
				if(wb == -1 && errno == EINTR) {
					fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Got EINTR from rsync, retrying\n");
					continue;
				} else if (wb < 0) {
					fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Cannot write to rsync, errno: %i (%s)\n", errno, strerror(errno));
					break;
				} else if (wb == 0) {
					fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Empty write, ending.\n");
					break;
				}
				total_wb += wb;
			}

			if(total_wb != rb) {
				fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Does not write all data stream, req: %i, wb:%i\n", rb, total_wb);
				break;
			}
		}
		else if(rb == -1 && errno == EINTR)
		{
			fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Got EINTR from rsync, retrying\n");
			continue;
		}
		else if(rb == 0)
		{
			printf("[rsync_wrap_lib::write_to_proxy] Empty read from rsync.\n");
			break;
		}
		else
		{
			fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Cannot read from rsync errno:%i (%s) rb:%i\n", errno, strerror(errno), rb);
			break;
		}
	}

	close(ctx->fd_in);
	ctx->fd_in = -1;
	ctx->is_run_to_proxy = false;
	fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Write from proxy end\n");
	return NULL;
}


void close_wrapper_lib(void)
{
	printf("[rsync_wrap_lib] Stopping...\n");
	st_wrapper_ctx.is_finished = true;

	while(st_wrapper_ctx.is_run_to_proxy) {
		sleep(1);
		pthread_kill(st_wrapper_ctx.thread_to_proxy, SIGUSR1);
	}

	if(st_wrapper_ctx.is_created_thread_to_proxy) {
		pthread_join(st_wrapper_ctx.thread_to_proxy, NULL);
		st_wrapper_ctx.is_created_thread_to_proxy = false;
	}

	while(st_wrapper_ctx.is_run_from_proxy) {
		sleep(1);
		pthread_kill(st_wrapper_ctx.thread_from_proxy, SIGUSR1);
	}

	if(st_wrapper_ctx.is_created_thread_from_proxy) {
		pthread_join(st_wrapper_ctx.thread_from_proxy, NULL);
		st_wrapper_ctx.is_created_thread_from_proxy = false;
	}

	if(st_wrapper_ctx.rsync_ctx) {
		st_api.func_destroy_rsync_proxy(st_wrapper_ctx.rsync_ctx);
		st_wrapper_ctx.rsync_ctx = NULL;
	}

	if(st_wrapper_ctx.fd_in != -1) {
		close(st_wrapper_ctx.fd_in);
		st_wrapper_ctx.fd_in = -1;
	}

	if(st_wrapper_ctx.fd_out != -1) {
		close(st_wrapper_ctx.fd_out);
		st_wrapper_ctx.fd_out = -1;
	}

	unload_wrapper_library(&st_api, NULL);
	printf("[rsync_wrap_lib] Stopped\n");
}

int open_wrapper_lib(int* fd_in, int* fd_out)
{
	if(!fd_in || !fd_out) {
		fprintf(stderr, "[rsync_wrap_lib] Invalid arguments\n");
		return 0;
	}

	*fd_in = -1;
	*fd_out = -1;

	char *wrapper_lib = getenv(RSYNC_WRAPPER_LIB);
	char *wrapper_lib_connect = getenv(RSYNC_WRAPPER_LIB_CONNECT_STR);
	if(!wrapper_lib || !wrapper_lib_connect) {
		return 0;
	}

	if(!load_wrapper_library(wrapper_lib, &st_api)) {
		fprintf(stderr, "[rsync_wrap_lib] Failed loading lib function from %s\n", wrapper_lib);
		return 0;
	}

	st_wrapper_ctx.rsync_ctx = st_api.func_create_rsync_proxy(wrapper_lib_connect);
	if(!st_wrapper_ctx.rsync_ctx){
		fprintf(stderr, "[rsync_wrap_lib] Failed to create context: %s\n", st_api.func_last_error());
		close_wrapper_lib();
		return 0;
	}
	st_wrapper_ctx.is_finished = false;

	// Caller/rsync -> proxy
	int pipe_to_proxy[2];
	if(pipe(pipe_to_proxy) == -1)
	{
		fprintf(stderr, "[rsync_wrap_lib] Failed to create write pipe: %i (%s)\n", errno, strerror(errno));
		close_wrapper_lib();
		return 0;
	}

	*fd_out = pipe_to_proxy[1];
	st_wrapper_ctx.fd_in = pipe_to_proxy[0];
	st_wrapper_ctx.is_run_to_proxy = true;
	if (pthread_create(&st_wrapper_ctx.thread_to_proxy, NULL, write_to_proxy, &st_wrapper_ctx) != 0) {
		fprintf(stderr, "[rsync_wrap_lib] Failed to create write thread\n");
		st_wrapper_ctx.is_run_to_proxy = false;
		close(*fd_out);
		*fd_out = -1;
		close_wrapper_lib();
		return 0;
	}
	st_wrapper_ctx.is_created_thread_to_proxy = true;

	// Proxy -> caller/rsync
	int pipe_from_proxy[2];
	if(pipe(pipe_from_proxy) == -1)
	{
		fprintf(stderr, "[rsync_wrap_lib] Failed to create read pipe: %i (%s)\n", errno, strerror(errno));
		close(*fd_out);
		*fd_out = -1;
		close_wrapper_lib();
		return 0;
	}
	*fd_in = pipe_from_proxy[0];
	st_wrapper_ctx.fd_out = pipe_from_proxy[1];
	st_wrapper_ctx.is_run_from_proxy = true;
	if (pthread_create(&st_wrapper_ctx.thread_from_proxy, NULL, read_from_proxy, &st_wrapper_ctx) != 0) {
		fprintf(stderr, "[rsync_wrap_lib] Failed to create read thread\n");
		st_wrapper_ctx.is_run_from_proxy = false;
		close(*fd_in);
		*fd_in = -1;
		close(*fd_out);
		*fd_out = -1;
		close_wrapper_lib();
		return 0;
	}
	st_wrapper_ctx.is_created_thread_from_proxy = true;

	atexit(close_wrapper_lib);
	printf("[rsync_wrap_lib] Use library %s\n", wrapper_lib);
	return 1;
}
