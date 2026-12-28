#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t app_id;
    int32_t unk0;
    char unk8[4];
    int32_t app_type;
    char title_id[10];
    char unk1a[0x2E];
} PscAppInfo;

typedef struct {
    int32_t type;
    int32_t req_id;
    int32_t priority;
    int32_t msg_id;
    int32_t target_id;
    int32_t user_id;
    int32_t unk1;
    int32_t unk2;
    int32_t app_id;
    int32_t error_num;
    int32_t unk3;
    uint8_t use_icon;
    char message[1024];
    char icon_uri[1024];
    char unk[1024];
} PscNotifReq;

struct psc_sockaddr {
    uint8_t sa_len;
    uint8_t sa_family;
    char sa_data[14];
};

struct psc_in_addr {
    uint32_t s_addr;
};

struct psc_sockaddr_in {
    uint8_t sin_len;
    uint8_t sin_family;
    uint16_t sin_port;
    struct psc_in_addr sin_addr;
    char sin_zero[8];
};

struct psc_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct psc_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

typedef void* PscPthread;

typedef struct {
    int32_t (*getpid)(void);
    int32_t (*get_app_info)(int32_t pid, PscAppInfo* info);
    int32_t (*send_notification)(int32_t device, PscNotifReq* req, size_t size, int32_t blocking);
    int32_t (*usleep)(uint32_t usec);
    uint64_t (*now_ms)(void);
    int32_t (*pthread_create)(PscPthread* thread, const void* attr, void* (*entry)(void*), void* arg, const char* name);
    int32_t (*pthread_join)(PscPthread thread, void** value_ptr);

    int32_t (*sysmod_load_internal)(uint32_t id);
    int32_t (*user_service_init)(void* params);
    int32_t (*user_service_get_login_list)(int32_t* ids);

    int32_t (*audio_out_init)(void);
    int32_t (*audio_out_open)(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
    int32_t (*audio_out_set_volume)(int32_t handle, int32_t flag, int32_t* vol);
    int32_t (*audio_out_get_port_state)(int32_t handle, void* state);
    int32_t (*audio_out_output)(int32_t handle, const void* ptr);
    int32_t (*audio_out_close)(int32_t handle);

    int32_t (*sock_open)(int32_t domain, int32_t type, int32_t protocol);
    int32_t (*sock_connect)(int32_t fd, const struct psc_sockaddr* addr, uint32_t addrlen);
    int32_t (*sock_fcntl)(int32_t fd, int32_t cmd, int32_t arg);
    int64_t (*sock_send)(int32_t fd, const void* buf, size_t len, int32_t flags);
    int64_t (*sock_recv)(int32_t fd, void* buf, size_t len, int32_t flags);
    int32_t (*sock_setsockopt)(int32_t fd, int32_t level, int32_t optname, const void* optval, uint32_t optlen);
    int32_t (*sock_getsockopt)(int32_t fd, int32_t level, int32_t optname, void* optval, uint32_t* optlen);
    int32_t (*sock_poll)(struct psc_pollfd* fds, uint32_t nfds, int32_t timeout);
    int32_t (*sock_shutdown)(int32_t fd, int32_t how);
    int32_t (*sock_close)(int32_t fd);
    int32_t (*get_errno)(void);

    uint16_t bridge_port;
    int32_t err_eintr;
    int32_t err_eagain;
    int32_t err_ewouldblock;
    int32_t err_einprogress;
    int32_t f_getfl;
    int32_t f_setfl;
    int32_t o_nonblock;
    int32_t af_inet;
    int32_t sock_stream;
    int32_t ipproto_tcp;
    int32_t tcp_nodelay;
    int32_t sol_socket;
    int32_t so_error;
    int32_t msg_nosignal;
    int16_t poll_in;
    int16_t poll_out;
    int16_t poll_err;
    int16_t poll_hup;
    int16_t poll_nval;
} PscPrxHostOps;

#ifdef PSC_PRX_HOST_TEST
void psc_prx_set_host_ops(const PscPrxHostOps* ops);
int32_t psc_prx_plugin_load(int32_t argc, const char* argv[]);
int32_t psc_prx_plugin_unload(int32_t argc, const char* argv[]);
int32_t psc_prx_module_stop(size_t args, const void* argp);
int psc_prx_get_state(void);
#endif

#ifdef __cplusplus
}
#endif
