/*
 * wulkan-host: runs the Vulkan commands of a WSL2 VM on the Windows GPU.
 *
 * Connects to the wulkand daemon in the VM over vsock, maps the memory section the VM
 * shares with Windows, and runs one Venus context (a thread) per guest process.
 */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "vkr_context.h"

#include "../proto/wulkan_proto.h"
#include "venus_hw.h"
#include "wk_pool.h"

#ifndef AF_HYPERV
#define AF_HYPERV 34
#endif
#define HV_PROTOCOL_RAW 1

struct sockaddr_hv {
   USHORT family, reserved;
   GUID vm, service;
};

static SOCKET sock;
static CRITICAL_SECTION send_lock;

static void
log_line(UNUSED enum virgl_log_level_flags level, const char *msg, UNUSED void *data)
{
   const size_t len = strlen(msg);
   fprintf(stderr, "%s%s", msg, len && msg[len - 1] == '\n' ? "" : "\n");
}

static __attribute__((noreturn)) void
die(const char *what)
{
   fprintf(stderr, "wulkan-host: %s (%d)\n", what, WSAGetLastError());
   /* no cleanup: other threads may still use everything, the kernel frees it */
   TerminateProcess(GetCurrentProcess(), 1);
   abort();
}

static bool
recv_all(void *buf, size_t len)
{
   for (char *p = buf; len;) {
      const int n = recv(sock, p, len > 1 << 20 ? 1 << 20 : (int)len, 0);
      if (n <= 0)
         return false;
      p += n;
      len -= n;
   }
   return true;
}

static void
send_all(const void *buf, size_t len)
{
   for (const char *p = buf; len;) {
      const int n = send(sock, p, (int)len, 0);
      if (n <= 0)
         die("send failed");
      p += n;
      len -= n;
   }
}

static void
send_msg(struct wk_msg msg, const void *payload)
{
   EnterCriticalSection(&send_lock);
   send_all(&msg, sizeof(msg));
   send_all(payload, msg.len);
   LeaveCriticalSection(&send_lock);
}

static void
retire_fence(uint32_t ctx_id, uint32_t ring, uint64_t fence_id)
{
   send_msg((struct wk_msg){ .type = WK_FENCE, .ctx = ctx_id, .ring = ring, .seq = fence_id },
            NULL);
}

/* resources, shared by all contexts */

struct resource {
   volatile long refs;
   uint64_t size;
   struct virgl_context_blob blob;
};

static SRWLOCK resources_lock = SRWLOCK_INIT;
static struct hash_table *resources; /* id to struct resource, owns one reference */
static struct hash_table *contexts;  /* id to struct context, used by the reader only */

static void
resource_unref(struct resource *res)
{
   if (!res || InterlockedDecrement(&res->refs))
      return;
   wk_block_unref(res->blob.block);
   if (res->blob.u.fd >= 0)
      os_close_fd(res->blob.u.fd);
   free(res);
}

static void
table_insert(struct hash_table *table, uint32_t id, void *data)
{
   _mesa_hash_table_insert(table, (void *)(uintptr_t)id, data);
}

static void *
table_find(struct hash_table *table, uint32_t id, bool remove)
{
   struct hash_entry *entry = _mesa_hash_table_search(table, (void *)(uintptr_t)id);
   void *data = entry ? entry->data : NULL;
   if (entry && remove)
      _mesa_hash_table_remove(table, entry);
   return data;
}

/* contexts */

struct work {
   struct work *next;
   struct wk_msg msg;
   struct resource *res; /* for WK_CTX_ATTACH, one reference */
   char payload[];
};

struct context {
   uint32_t id;
   SRWLOCK lock;
   CONDITION_VARIABLE cond;
   struct work *head, **tail;
};

static void
blob_create(struct vkr_context *vkr, struct work *work)
{
   struct wk_blob_created reply = { .err = -12 /* ENOMEM */, .pool_offset = WK_NO_OFFSET };
   struct wk_blob_create req;
   memcpy(&req, work->payload, sizeof(req));
   const size_t cmd_size = work->msg.len - sizeof(req);

   struct resource *res = calloc(1, sizeof(*res));
   if (res && vkr &&
       (!cmd_size ||
        vkr_context_submit_cmd(vkr, work->payload + sizeof(req), cmd_size)) &&
       vkr_context_create_resource(vkr, req.res, req.blob_id, req.size, req.flags,
                                   &res->blob)) {
      res->refs = 1;
      res->size = req.size;
      if (res->blob.block)
         reply.pool_offset = res->blob.block->offset;
      reply.err = 0;
      AcquireSRWLockExclusive(&resources_lock);
      table_insert(resources, req.res, res);
      ReleaseSRWLockExclusive(&resources_lock);
   } else {
      free(res);
   }

   send_msg((struct wk_msg){ .type = WK_BLOB_CREATED, .len = sizeof(reply),
                             .ctx = work->msg.ctx, .seq = work->msg.seq },
            &reply);
}

static DWORD WINAPI
context_thread(void *arg)
{
   struct context *ctx = arg;
   struct vkr_context *vkr = NULL;

   for (bool running = true; running;) {
      AcquireSRWLockExclusive(&ctx->lock);
      while (!ctx->head)
         SleepConditionVariableSRW(&ctx->cond, &ctx->lock, INFINITE, 0);
      struct work *work = ctx->head;
      ctx->head = work->next;
      if (!ctx->head)
         ctx->tail = &ctx->head;
      ReleaseSRWLockExclusive(&ctx->lock);

      const struct wk_msg *msg = &work->msg;
      uint32_t res_id = 0;
      if (msg->len >= sizeof(res_id))
         memcpy(&res_id, work->payload, sizeof(res_id));

      switch (msg->type) {
      case WK_CTX_CREATE:
         vkr = vkr_context_create(ctx->id, retire_fence, msg->len, work->payload);
         if (!vkr)
            fprintf(stderr, "context %u: creation failed\n", ctx->id);
         break;
      case WK_CTX_DESTROY:
         running = false;
         break;
      case WK_SUBMIT:
         if (msg->len && vkr)
            vkr_context_submit_cmd(vkr, work->payload, msg->len);
         /* a broken context must not leave the guest waiting */
         if (msg->seq && (!vkr || vkr_context_get_fatal(vkr) ||
                          !vkr_context_submit_fence(vkr, VIRGL_RENDERER_FENCE_FLAG_MERGEABLE,
                                                    msg->ring, msg->seq)))
            retire_fence(ctx->id, msg->ring, msg->seq);
         break;
      case WK_BLOB_CREATE:
         blob_create(vkr, work);
         break;
      case WK_CTX_ATTACH:
         /* the context that created the resource has it already */
         if (vkr && work->res && !vkr_context_get_resource(vkr, res_id) &&
             !vkr_context_import_resource(vkr, res_id, &work->res->blob, work->res->size))
            fprintf(stderr, "context %u: cannot attach resource %u\n", ctx->id, res_id);
         break;
      case WK_CTX_DETACH:
         if (vkr)
            vkr_context_destroy_resource(vkr, res_id);
         break;
      }
      resource_unref(work->res);
      free(work);
   }

   if (vkr)
      vkr_context_destroy(vkr);
   free(ctx);
   return 0;
}

static struct context *
context_start(uint32_t id)
{
   struct context *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      die("out of memory");
   ctx->id = id;
   ctx->tail = &ctx->head;
   HANDLE thread = CreateThread(NULL, 0, context_thread, ctx, 0, NULL);
   if (!thread)
      die("cannot start a thread");
   CloseHandle(thread);
   table_insert(contexts, id, ctx);
   return ctx;
}

static void
handle_msg(struct work *work)
{
   const struct wk_msg *msg = &work->msg;
   uint32_t res_id = 0;

   const size_t min_len = msg->type == WK_BLOB_CREATE ? sizeof(struct wk_blob_create)
                          : msg->type == WK_CTX_ATTACH || msg->type == WK_CTX_DETACH ||
                                msg->type == WK_RES_UNREF
                             ? sizeof(res_id)
                             : 0;
   if (msg->len < min_len)
      die("short message");
   if (msg->len >= sizeof(res_id))
      memcpy(&res_id, work->payload, sizeof(res_id));

   if (msg->type == WK_RES_UNREF) {
      AcquireSRWLockExclusive(&resources_lock);
      struct resource *res = table_find(resources, res_id, true);
      ReleaseSRWLockExclusive(&resources_lock);
      resource_unref(res);
      free(work);
      return;
   }

   struct context *ctx = msg->type == WK_CTX_CREATE
                            ? context_start(msg->ctx)
                            : table_find(contexts, msg->ctx, msg->type == WK_CTX_DESTROY);
   if (!ctx)
      die("message for an unknown context");

   /* Look the resource up here: a WK_RES_UNREF may follow before the thread runs. */
   if (msg->type == WK_CTX_ATTACH) {
      AcquireSRWLockShared(&resources_lock);
      work->res = table_find(resources, res_id, false);
      if (work->res)
         InterlockedIncrement(&work->res->refs);
      ReleaseSRWLockShared(&resources_lock);
   }

   AcquireSRWLockExclusive(&ctx->lock);
   *ctx->tail = work;
   ctx->tail = &work->next;
   /* wake under the lock: the thread frees ctx after WK_CTX_DESTROY */
   WakeConditionVariable(&ctx->cond);
   ReleaseSRWLockExclusive(&ctx->lock);
}

static void
print_address(const char *what, char *addr)
{
   HMODULE module = NULL;
   char name[MAX_PATH] = "?";
   GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                         GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      addr, &module);
   GetModuleFileNameA(module, name, sizeof(name));
   fprintf(stderr, "%s %s+%llx\n", what, name, (unsigned long long)(addr - (char *)module));
}

static LONG WINAPI
on_crash(EXCEPTION_POINTERS *e)
{
   fprintf(stderr, "crash %08lx\n", e->ExceptionRecord->ExceptionCode);
   print_address("at", e->ExceptionRecord->ExceptionAddress);
   void *stack[40];
   const int depth = RtlCaptureStackBackTrace(0, 40, stack, NULL);
   for (int i = 0; i < depth; i++)
      print_address("  from", stack[i]);
   return EXCEPTION_EXECUTE_HANDLER;
}

static void
connect_to_vm(const char *vm_id, unsigned port)
{
   struct sockaddr_hv addr = { .family = AF_HYPERV };
   unsigned d[11];
   if (sscanf(vm_id, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d[0], &d[1], &d[2], &d[3],
              &d[4], &d[5], &d[6], &d[7], &d[8], &d[9], &d[10]) != 11)
      die("bad VM id, use the output of `wslinfo --vm-id`");
   addr.vm = (GUID){ d[0], (USHORT)d[1], (USHORT)d[2],
                     { d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10] } };
   /* Hyper-V's mapping of a Linux vsock port to a service id */
   addr.service = (GUID){ port, 0xfacb, 0x11e6,
                          { 0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3 } };

   for (bool first = true;; first = false) {
      sock = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
      if (sock == INVALID_SOCKET)
         die("no Hyper-V sockets");
      /* without this an attempt hangs far longer when wulkand is not up yet */
      const ULONG timeout_ms = 1000;
      setsockopt(sock, HV_PROTOCOL_RAW, 1 /* HVSOCKET_CONNECT_TIMEOUT */,
                 (const char *)&timeout_ms, sizeof(timeout_ms));
      if (!connect(sock, (struct sockaddr *)&addr, sizeof(addr)))
         return;
      if (first)
         fprintf(stderr, "waiting for wulkand (%d)\n", WSAGetLastError());
      closesocket(sock);
      Sleep(500);
   }
}

/*
 * One Vulkan instance for as long as we run. Without any the loader unloads the
 * Windows driver, and loading it again takes over 3 s: a compositor that probes
 * its devices one by one would wait for that every time.
 */
static DWORD WINAPI
keep_driver_loaded(UNUSED void *arg)
{
   HMODULE vulkan = LoadLibraryA("vulkan-1.dll");
   PFN_vkCreateInstance create =
      vulkan ? (PFN_vkCreateInstance)(void *)GetProcAddress(vulkan, "vkCreateInstance") : NULL;
   VkInstance instance;
   if (!create || create(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO },
                         NULL, &instance) != VK_SUCCESS)
      fprintf(stderr, "cannot load the Vulkan driver ahead\n");
   return 0;
}

int
main(int argc, char **argv)
{
   setvbuf(stderr, NULL, _IONBF, 0);
   if (argc < 2) {
      fprintf(stderr, "usage: wulkan-host <vm id> [vsock port]\n");
      return 2;
   }
   SetUnhandledExceptionFilter(on_crash);
   /* the task scheduler starts programs below normal, and every frame waits for this one */
   SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
   InitializeCriticalSection(&send_lock);
   WSADATA wsa;
   if (WSAStartup(MAKEWORD(2, 2), &wsa))
      die("WSAStartup failed");

   static const struct vkr_renderer_callbacks callbacks = { log_line, retire_fence };
   if (!vkr_renderer_init(VKR_RENDERER_THREAD_SYNC | VKR_RENDERER_ASYNC_FENCE_CB, &callbacks))
      die("vkr_renderer_init failed");
   resources = _mesa_hash_table_create(NULL, _mesa_hash_pointer, _mesa_key_pointer_equal);
   contexts = _mesa_hash_table_create(NULL, _mesa_hash_pointer, _mesa_key_pointer_equal);

   CreateThread(NULL, 0, keep_driver_loaded, NULL, 0, NULL);
   connect_to_vm(argv[1], argc > 2 ? atoi(argv[2]) : WK_VSOCK_PORT);

   struct wk_msg msg;
   struct wk_hello hello;
   if (!recv_all(&msg, sizeof(msg)) || msg.type != WK_HELLO || msg.len != sizeof(hello) ||
       !recv_all(&hello, sizeof(hello)) || hello.version != WK_PROTO_VERSION)
      die("bad hello");
   hello.section[sizeof(hello.section) - 1] = 0;
   HANDLE section = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, hello.section);
   if (!section) {
      /* names are case-sensitive, and WSL before 3.1 has the VM id in upper case */
      CharUpperBuffA(hello.section + strlen("WSL\\"), 36);
      section = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, hello.section);
   }
   void *base = section ? MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, hello.pool_size)
                        : NULL;
   if (!base) {
      fprintf(stderr, "cannot map section %s: error %lu\n", hello.section, GetLastError());
      return 1;
   }
   wk_pool_init(base, hello.pool_size);

   struct virgl_renderer_capset_venus capset;
   vkr_get_capset(&capset, 0);
   send_msg((struct wk_msg){ .type = WK_CAPSET, .len = sizeof(capset) }, &capset);
   fprintf(stderr, "connected, pool of %llu MiB\n",
           (unsigned long long)hello.pool_size >> 20);

   while (recv_all(&msg, sizeof(msg))) {
      struct work *work = malloc(sizeof(*work) + msg.len);
      if (!work)
         die("out of memory");
      work->next = NULL;
      work->msg = msg;
      work->res = NULL;
      if (!recv_all(work->payload, msg.len))
         break;
      handle_msg(work);
   }
   die("connection closed");
}
