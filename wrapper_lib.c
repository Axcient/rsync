#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <signal.h>

int socketpair_tcp(int fd[2]);

#define BUFF_SIZE (65536)
#define WRAP_LOG_SIZE (65536)
#define WRAP_LOG_LINE_MAX (1024)
#define RSYNC_WRAPPER_LIB "RSYNC_WRAPPER_LIB"
#define RSYNC_WRAPPER_LIB_CONNECT_STR "RSYNC_WRAPPER_LIB_CONNECT_STR"
#define RSYNC_WRAPPER_LOG "RSYNC_WRAPPER_LOG"

static char st_wrap_log_buf[WRAP_LOG_SIZE];
static size_t st_wrap_log_head;
static size_t st_wrap_log_len;
static pthread_mutex_t st_wrap_log_mutex = PTHREAD_MUTEX_INITIALIZER;

static void wrap_log_append_bytes(const char *data, size_t n)
{
	if (n == 0) {
		return;
	}
	if (n >= WRAP_LOG_SIZE) {
		data += n - WRAP_LOG_SIZE;
		n = WRAP_LOG_SIZE;
	}

	pthread_mutex_lock(&st_wrap_log_mutex);
	if (n >= WRAP_LOG_SIZE) {
		memcpy(st_wrap_log_buf, data, WRAP_LOG_SIZE);
		st_wrap_log_head = 0;
		st_wrap_log_len = WRAP_LOG_SIZE;
	} else {
		size_t first = WRAP_LOG_SIZE - st_wrap_log_head;
		if (first > n) {
			first = n;
		}
		memcpy(st_wrap_log_buf + st_wrap_log_head, data, first);
		if (first < n) {
			memcpy(st_wrap_log_buf, data + first, n - first);
		}
		st_wrap_log_head = (st_wrap_log_head + n) % WRAP_LOG_SIZE;
		st_wrap_log_len += n;
		if (st_wrap_log_len > WRAP_LOG_SIZE) {
			st_wrap_log_len = WRAP_LOG_SIZE;
		}
	}
	pthread_mutex_unlock(&st_wrap_log_mutex);
}

static void wrap_log(const char *fmt, ...)
{
	char line[WRAP_LOG_LINE_MAX];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if ((size_t)n >= sizeof(line)) {
		n = (int)sizeof(line) - 1;
	}
	wrap_log_append_bytes(line, (size_t)n);
}

static void wrap_log_flush(void)
{
	char *path;
	FILE *fp;
	size_t start;
	size_t first;

	path = getenv(RSYNC_WRAPPER_LOG);
	if (!path || path[0] == '\0') {
		return;
	}

	fp = fopen(path, "w");
	if (!fp) {
		fprintf(stderr, "[rsync_wrap_lib] Failed to open log file %s: %s\n",
			path, strerror(errno));
		return;
	}

	pthread_mutex_lock(&st_wrap_log_mutex);
	start = (st_wrap_log_head + WRAP_LOG_SIZE - st_wrap_log_len) % WRAP_LOG_SIZE;
	first = WRAP_LOG_SIZE - start;
	if (first > st_wrap_log_len) {
		first = st_wrap_log_len;
	}
	if (first > 0 && fwrite(st_wrap_log_buf + start, 1, first, fp) != first) {
		pthread_mutex_unlock(&st_wrap_log_mutex);
		fprintf(stderr, "[rsync_wrap_lib] Failed to write log file %s: %s\n",
			path, strerror(errno));
		fclose(fp);
		return;
	}
	if (first < st_wrap_log_len) {
		size_t second = st_wrap_log_len - first;
		if (fwrite(st_wrap_log_buf, 1, second, fp) != second) {
			pthread_mutex_unlock(&st_wrap_log_mutex);
			fprintf(stderr, "[rsync_wrap_lib] Failed to write log file %s: %s\n",
				path, strerror(errno));
			fclose(fp);
			return;
		}
	}
	pthread_mutex_unlock(&st_wrap_log_mutex);

	if (fclose(fp) != 0) {
		fprintf(stderr, "[rsync_wrap_lib] Failed to close log file %s: %s\n",
			path, strerror(errno));
	}
}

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
	 bool is_created_thread_to_proxy;
	 bool is_created_thread_from_proxy;
	 int fd_in;
	 int fd_out;
} wrapper_ctx_t;

wrapper_ctx_t st_wrapper_ctx = {
    .rsync_ctx = NULL,
    .is_finished = true,
    .is_created_thread_to_proxy = false,
    .is_created_thread_from_proxy = false,
    .fd_in = -1,
    .fd_out = -1,
};

static void unload_wrapper_library(wrapper_api_t* api, const char* err_msg)
{
	if(err_msg) {
		wrap_log("%s", err_msg);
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
		wrap_log("[rsync_wrap_lib] Failed input args for load_wrapper_library\n");
		return false;
	}

	api->lib_handle = dlopen(lib_name, RTLD_LAZY|RTLD_LOCAL);
	if(!api->lib_handle) {
	   wrap_log("[rsync_wrap_lib] Failed loading lib %s\n", lib_name);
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
					wrap_log("[rsync_wrap_lib::read_from_proxy] Got EINTR from rsync, retrying\n");
					continue;
				} else if (wb < 0) {
					wrap_log("[rsync_wrap_lib::read_from_proxy] Cannot write to rsync, errno: %i (%s)\n", errno, strerror(errno));
					break;
				} else if (wb == 0) {
					wrap_log("[rsync_wrap_lib::read_from_proxy] Empty write, ending.\n");
					break;
				}
				total_wb += wb;
			}

			if(total_wb != rb) {
				wrap_log("[rsync_wrap_lib::read_from_proxy] Does not write all data stream, req: %i, wb:%i\n", rb, total_wb);
				break;
			}
		} else if(rb == 0) {
			wrap_log("[rsync_wrap_lib::read_from_proxy] Empty read from proxy.\n");
			break;
		} else if(rb == -1 && errno == EINTR) {
			wrap_log("[rsync_wrap_lib::read_from_proxy] Got EINTR from proxy, retrying\n");
			continue;
		} else {
			wrap_log("[rsync_wrap_lib::read_from_proxy] Cannot read from proxy errno:%i (%s, %s) rb:%i\n", errno, strerror(errno), st_api.func_last_error(), rb);
			break;
		}
	}

	close(ctx->fd_out);
	ctx->fd_out = -1;
	wrap_log("[rsync_wrap_lib::read_from_proxy] Read from proxy end\n");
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
					wrap_log("[rsync_wrap_lib::write_to_proxy] Got EINTR from proxy, retrying\n");
					continue;
				} else if (wb < 0) {
					wrap_log("[rsync_wrap_lib::write_to_proxy] Cannot write to proxy, errno: %i (%s)\n", errno, strerror(errno));
					break;
				} else if (wb == 0) {
					wrap_log("[rsync_wrap_lib::write_to_proxy] Empty write, ending.\n");
					break;
				}
				total_wb += wb;
			}

			if(total_wb != rb) {
				wrap_log("[rsync_wrap_lib::write_to_proxy] Does not write all data stream, req: %i, wb:%i\n", rb, total_wb);
				break;
			}
		}
		else if(rb == -1 && errno == EINTR)
		{
			wrap_log("[rsync_wrap_lib::write_to_proxy] Got EINTR from rsync, retrying\n");
			continue;
		}
		else if(rb == 0)
		{
			wrap_log("[rsync_wrap_lib::write_to_proxy] Empty read from rsync.\n");
			break;
		}
		else
		{
			wrap_log("[rsync_wrap_lib::write_to_proxy] Cannot read from rsync errno:%i (%s) rb:%i\n", errno, strerror(errno), rb);
			break;
		}
	}

	close(ctx->fd_in);
	ctx->fd_in = -1;
	wrap_log("[rsync_wrap_lib::write_to_proxy] Write to proxy end\n");
	return NULL;
}


void close_wrapper_lib(void)
{
	wrap_log("[rsync_wrap_lib] Stopping...\n");
	st_wrapper_ctx.is_finished = true;

	if(st_wrapper_ctx.fd_in != -1) {
		close(st_wrapper_ctx.fd_in);
		st_wrapper_ctx.fd_in = -1;
	}

	if(st_wrapper_ctx.fd_out != -1) {
		close(st_wrapper_ctx.fd_out);
		st_wrapper_ctx.fd_out = -1;
	}

	wrap_log("[rsync_wrap_lib] Stopping thread_to_proxy...\n");
	if(st_wrapper_ctx.is_created_thread_to_proxy) {
		pthread_kill(st_wrapper_ctx.thread_to_proxy, SIGUSR1);
		pthread_join(st_wrapper_ctx.thread_to_proxy, NULL);
		st_wrapper_ctx.is_created_thread_to_proxy = false;
	}

	wrap_log("[rsync_wrap_lib] Stopping ctx...\n");
	if(st_wrapper_ctx.rsync_ctx) {
		st_api.func_destroy_rsync_proxy(st_wrapper_ctx.rsync_ctx);
		st_wrapper_ctx.rsync_ctx = NULL;
	}

	wrap_log("[rsync_wrap_lib] Stopping thread_from_proxy...\n");
	if(st_wrapper_ctx.is_created_thread_from_proxy) {
		pthread_kill(st_wrapper_ctx.thread_from_proxy, SIGUSR1);
		pthread_join(st_wrapper_ctx.thread_from_proxy, NULL);
		st_wrapper_ctx.is_created_thread_from_proxy = false;
	}

	unload_wrapper_library(&st_api, NULL);
	wrap_log("[rsync_wrap_lib] Stopped\n");
	wrap_log_flush();
}

int open_wrapper_lib(void)
{
	int fd[2];

	if (socketpair_tcp(fd) != 0) {
		wrap_log("[rsync_wrap_lib] socketpair_tcp failed\n");
		return -1;
	}

	char *wrapper_lib = getenv(RSYNC_WRAPPER_LIB);
	char *wrapper_lib_connect = getenv(RSYNC_WRAPPER_LIB_CONNECT_STR);
	if(!wrapper_lib || !wrapper_lib_connect) {
		return -1;
	}

	if(!load_wrapper_library(wrapper_lib, &st_api)) {
		wrap_log("[rsync_wrap_lib] Failed loading lib function from %s\n", wrapper_lib);
		return -1;
	}

	st_wrapper_ctx.rsync_ctx = st_api.func_create_rsync_proxy(wrapper_lib_connect);
	if(!st_wrapper_ctx.rsync_ctx){
		wrap_log("[rsync_wrap_lib] Failed to create context: %s\n", st_api.func_last_error());
		close_wrapper_lib();
		return -1;
	}
	st_wrapper_ctx.is_finished = false;

	// Caller/rsync -> proxy
	int pipe_to_proxy[2];
	if(pipe(pipe_to_proxy) == -1)
	{
		wrap_log("[rsync_wrap_lib] Failed to create write pipe: %i (%s)\n", errno, strerror(errno));
		close_wrapper_lib();
		return -1;
	}

	//st_wrapper_ctx.pipe_fd_out = pipe_to_proxy[1];
	st_wrapper_ctx.fd_in = fd[1];
	if (pthread_create(&st_wrapper_ctx.thread_to_proxy, NULL, write_to_proxy, &st_wrapper_ctx) != 0) {
		wrap_log("[rsync_wrap_lib] Failed to create write thread\n");
		close_wrapper_lib();
		return -1;
	}
	st_wrapper_ctx.is_created_thread_to_proxy = true;

	// Proxy -> caller/rsync
	int pipe_from_proxy[2];
	if(pipe(pipe_from_proxy) == -1)
	{
		wrap_log("[rsync_wrap_lib] Failed to create read pipe: %i (%s)\n", errno, strerror(errno));
		close_wrapper_lib();
		return -1;
	}
	//st_wrapper_ctx.pipe_fd_in = pipe_from_proxy[0];
	st_wrapper_ctx.fd_out = fd[1];
	if (pthread_create(&st_wrapper_ctx.thread_from_proxy, NULL, read_from_proxy, &st_wrapper_ctx) != 0) {
		wrap_log("[rsync_wrap_lib] Failed to create read thread\n");
		close_wrapper_lib();
		return -1;
	}
	st_wrapper_ctx.is_created_thread_from_proxy = true;

	wrap_log("[rsync_wrap_lib] Use library %s\n", wrapper_lib);
	return fd[0];
}
