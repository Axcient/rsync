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
#define WRAP_LOG_SIZE_MAX (65536)
#define WRAP_LOG_ITEM_COUNT (32)
#define WRAP_LOG_LINE_MAX (1024)
#define RSYNC_WRAPPER_LIB "RSYNC_WRAPPER_LIB"
#define RSYNC_WRAPPER_LIB_CONNECT_STR "RSYNC_WRAPPER_LIB_CONNECT_STR"
#define RSYNC_WRAPPER_LOG "RSYNC_WRAPPER_LOG"
	
typedef enum _wrap_log_direction_t {
	WRAP_LOG_DIRECTION_TO_PROXY = 0,
	WRAP_LOG_DIRECTION_FROM_PROXY = 1,
} wrap_log_direction_t;

typedef struct _wrap_log_item_t {
	wrap_log_direction_t direction;
	char data[WRAP_LOG_SIZE_MAX];
	size_t size;
} wrap_log_item_t;

typedef struct _wrap_log_t {
	bool is_enabled;
	wrap_log_item_t items[WRAP_LOG_ITEM_COUNT];
	size_t head;
	size_t len;
	pthread_mutex_t mutex;
} wrap_log_t;

static wrap_log_t st_wrap_log = {
	.is_enabled = false,
	.items = {{.direction = WRAP_LOG_DIRECTION_TO_PROXY, .data = {0}, .size = 0}},
	.head = 0,
	.len = 0,
	.mutex = PTHREAD_MUTEX_INITIALIZER,
};

static void wrap_log_append_bytes(wrap_log_t* log, wrap_log_direction_t direction, const char *data, size_t n)
{
	if (!log->is_enabled) {
		return;
	}

	pthread_mutex_lock(&log->mutex);		
	if (log->len >= WRAP_LOG_ITEM_COUNT) {
		log->head = (log->head + 1) % WRAP_LOG_ITEM_COUNT;
		log->len--;
	}

	const size_t pos = (log->head + WRAP_LOG_ITEM_COUNT - log->len) % WRAP_LOG_ITEM_COUNT;
	const size_t cnt =  n < WRAP_LOG_SIZE_MAX ? n : WRAP_LOG_SIZE_MAX;
	log->items[pos].direction = direction;
	memcpy(log->items[pos].data, data, cnt);
	log->items[pos].size = cnt;
	log->len++;
	pthread_mutex_unlock(&log->mutex);
}

static void wrap_log_dump_hex(FILE* fp, const wrap_log_item_t* item)
{
	fprintf(fp, "%s\n", item->direction == WRAP_LOG_DIRECTION_TO_PROXY ? "r -> p" : "r <- p");
	for (size_t i = 0; i < item->size; i++) {
		fprintf(fp, "%02x ", (unsigned char)item->data[i]);
		if ((i + 1) % 16 == 0) {
			fprintf(fp, "  ");
			for (size_t j = 0; j < 16; j++) {
				unsigned char ch = item->data[i - 15 + j];
				if (ch < 32 || ch > 126) {
					fprintf(fp, ".");
				} else {
					fprintf(fp, "%c", ch);
				}
			}
			fprintf(fp, "\n");
		}
	}	
	fprintf(fp, "\n");
}

static void wrap_log_flush(void)
{
	char *path;
	FILE *fp;
	size_t start;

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

	pthread_mutex_lock(&st_wrap_log.mutex);
	start = (st_wrap_log.head + WRAP_LOG_ITEM_COUNT - st_wrap_log.len) % WRAP_LOG_ITEM_COUNT;
	for (size_t i = 0; i < st_wrap_log.len; i++) {
		const wrap_log_item_t* item = &st_wrap_log.items[(start + i) % WRAP_LOG_ITEM_COUNT];
		wrap_log_dump_hex(fp, item);
	}
	pthread_mutex_unlock(&st_wrap_log.mutex);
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
			wrap_log_append_bytes(&st_wrap_log, WRAP_LOG_DIRECTION_FROM_PROXY, buff, rb);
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
			fprintf(stderr, "[rsync_wrap_lib::read_from_proxy] Empty read from proxy.\n");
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
			wrap_log_append_bytes(&st_wrap_log, WRAP_LOG_DIRECTION_TO_PROXY, buff, rb);
			int total_wb = 0;
			while(total_wb < rb && !ctx->is_finished) {
				const int wb = st_api.func_write_data(ctx->rsync_ctx, buff + total_wb, rb - total_wb);
				if(wb == -1 && errno == EINTR) {
					fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Got EINTR from proxy, retrying\n");
					continue;
				} else if (wb < 0) {
					fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Cannot write to proxy, errno: %i (%s)\n", errno, strerror(errno));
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
			fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Empty read from rsync.\n");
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
	fprintf(stderr, "[rsync_wrap_lib::write_to_proxy] Write to proxy end\n");
	return NULL;
}


void close_wrapper_lib(void)
{
	fprintf(stderr, "[rsync_wrap_lib] Stopping...\n");
	st_wrapper_ctx.is_finished = true;

	if(st_wrapper_ctx.fd_in != -1) {
		close(st_wrapper_ctx.fd_in);
		st_wrapper_ctx.fd_in = -1;
	}

	if(st_wrapper_ctx.fd_out != -1) {
		close(st_wrapper_ctx.fd_out);
		st_wrapper_ctx.fd_out = -1;
	}

	fprintf(stderr, "[rsync_wrap_lib] Stopping thread_to_proxy...\n");
	if(st_wrapper_ctx.is_created_thread_to_proxy) {
		pthread_kill(st_wrapper_ctx.thread_to_proxy, SIGUSR1);
		pthread_join(st_wrapper_ctx.thread_to_proxy, NULL);
		st_wrapper_ctx.is_created_thread_to_proxy = false;
	}

	fprintf(stderr, "[rsync_wrap_lib] Stopping ctx...\n");
	if(st_wrapper_ctx.rsync_ctx) {
		st_api.func_destroy_rsync_proxy(st_wrapper_ctx.rsync_ctx);
		st_wrapper_ctx.rsync_ctx = NULL;
	}

	fprintf(stderr, "[rsync_wrap_lib] Stopping thread_from_proxy...\n");
	if(st_wrapper_ctx.is_created_thread_from_proxy) {
		pthread_kill(st_wrapper_ctx.thread_from_proxy, SIGUSR1);
		pthread_join(st_wrapper_ctx.thread_from_proxy, NULL);
		st_wrapper_ctx.is_created_thread_from_proxy = false;
	}

	unload_wrapper_library(&st_api, NULL);
	fprintf(stderr, "[rsync_wrap_lib] Stopped\n");
	wrap_log_flush();
}

int open_wrapper_lib(void)
{
	int fd[2];

	if (socketpair_tcp(fd) != 0) {
		fprintf(stderr, "[rsync_wrap_lib] socketpair_tcp failed\n");
		return -1;
	}

	char *wrapper_lib = getenv(RSYNC_WRAPPER_LIB);
	char *wrapper_lib_connect = getenv(RSYNC_WRAPPER_LIB_CONNECT_STR);
	if(!wrapper_lib || !wrapper_lib_connect) {
		return -1;
	}

	if(!load_wrapper_library(wrapper_lib, &st_api)) {
		fprintf(stderr, "[rsync_wrap_lib] Failed loading lib function from %s\n", wrapper_lib);
		return -1;
	}

	st_wrapper_ctx.rsync_ctx = st_api.func_create_rsync_proxy(wrapper_lib_connect);
	if(!st_wrapper_ctx.rsync_ctx){
		fprintf(stderr, "[rsync_wrap_lib] Failed to create context: %s\n", st_api.func_last_error());
		close_wrapper_lib();
		return -1;	
	}
	st_wrapper_ctx.is_finished = false;

	const char* log_path = getenv(RSYNC_WRAPPER_LOG);
	if (log_path && log_path[0] != '\0') {
		st_wrap_log.is_enabled = true;
	}

	// Caller/rsync -> proxy
	int pipe_to_proxy[2];
	if(pipe(pipe_to_proxy) == -1)
	{
		fprintf(stderr, "[rsync_wrap_lib] Failed to create write pipe: %i (%s)\n", errno, strerror(errno));
		close_wrapper_lib();
		return -1;
	}

	//st_wrapper_ctx.pipe_fd_out = pipe_to_proxy[1];
	st_wrapper_ctx.fd_in = fd[1];
	if (pthread_create(&st_wrapper_ctx.thread_to_proxy, NULL, write_to_proxy, &st_wrapper_ctx) != 0) {
		fprintf(stderr, "[rsync_wrap_lib] Failed to create write thread\n");
		close_wrapper_lib();
		return -1;
	}
	st_wrapper_ctx.is_created_thread_to_proxy = true;

	// Proxy -> caller/rsync
	int pipe_from_proxy[2];
	if(pipe(pipe_from_proxy) == -1)
	{
		fprintf(stderr, "[rsync_wrap_lib] Failed to create read pipe: %i (%s)\n", errno, strerror(errno));
		close_wrapper_lib();
		return -1;
	}
	//st_wrapper_ctx.pipe_fd_in = pipe_from_proxy[0];
	st_wrapper_ctx.fd_out = fd[1];
	if (pthread_create(&st_wrapper_ctx.thread_from_proxy, NULL, read_from_proxy, &st_wrapper_ctx) != 0) {
		fprintf(stderr, "[rsync_wrap_lib] Failed to create read thread\n");
		close_wrapper_lib();
		return -1;
	}
	st_wrapper_ctx.is_created_thread_from_proxy = true;

	fprintf(stderr, "[rsync_wrap_lib] Use library %s\n", wrapper_lib);
	return fd[0];
}
