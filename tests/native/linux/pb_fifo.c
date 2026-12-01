/* Run individual FIFO decoder passes against the NV2A MMIO handlers.
 * Count first-write callbacks to check when vertex barriers are armed. */
#include "hw/xbox/hle/pb/pbmode.c"
#include "native/core/mmio.h"
#include "native/dev/dev.h"
#include "native/state/sections.h"
#include "tests/hle/hle_test.h"

#define GPU 0xFD000000u
#define USER 0x800040u
#define CACHE NV_PFIFO_CACHE1_DMA_PUT

static uint32_t ram[2048];
static unsigned stores;

static void write_reg(uint32_t off, unsigned size, uint64_t value)
{
    HT_CHECK(nc_mmio_access(GPU + off, size, true, &value));
}

static void check_alias(const uint8_t *page, unsigned offset, uint32_t expected)
{
    uint64_t v = 0;
    HT_CHECK(nc_mmio_access(GPU + USER + offset, 4, false, &v));
    HT_EQ_U32(v, expected);
    HT_EQ_U32(nc_rd32(page + (USER & 4095u) + offset), expected);
}

static void register_aliases(void)
{
    NcMmioDirect pages[NC_MMIO_DIRECT_MAX];
    const unsigned n = nc_mmio_direct_list(pages, NC_MMIO_DIRECT_MAX);
    uint8_t *page = NULL;
    for (unsigned i = 0; i < n; i++) {
        if (pages[i].addr == GPU + (USER & ~4095u)) {
            page = pages[i].host;
        }
    }
    HT_CHECK(page != NULL);
    if (!page) {
        return;
    }

    /* A legacy NV2A section has only the CACHE1 words. */
    hle_host_gpu_reg_set(CACHE, 0x1100);
    hle_host_gpu_reg_set(CACHE + 4, 0x1000);
    hle_host_gpu_reg_set(CACHE + 8, 0x11223344);
    NcBuf old = {0};
    HT_CHECK(nc_nv2a_state_save(&old));
    hle_host_pb_mode(true);
    NcRd rd = {.p = old.p, .len = old.len};
    HT_CHECK(nc_nv2a_state_load(&rd, NC_STATE_V_NV2A));
    nc_buf_free(&old);
    check_alias(page, 0, 0x1100);
    check_alias(page, 4, 0x1000);
    check_alias(page, 8, 0x11223344);

    write_reg(USER + 9, 1, 0xaa);
    check_alias(page, 8, 0x11223344);
    write_reg(USER + 10, 4, 0xaabbccdd);
    check_alias(page, 8, 0x11223344);
    HT_EQ_U32(nc_rd16(page + (USER & 4095u) + 12), 0xaabb);

    write_reg(CACHE, 8, UINT64_C(0x0000123400005678));
    check_alias(page, 0, 0x5678);
    check_alias(page, 4, 0x1234);
    write_reg(CACHE + 7, 2, 0xbbaa);
    check_alias(page, 4, 0xaa001234);
    check_alias(page, 8, 0x112233bb);
    write_reg(CACHE - 1, 2, 0xccdd);
    check_alias(page, 0, 0x56cc);
    hle_host_gpu_reg_mask(CACHE + 8, 0xff, 0x11);
    check_alias(page, 8, 0x11223311);
}

static void count_store(void)
{
    stores++;
}

static void *one_pass(void *unused)
{
    hle_sem_wait(&g_pb.kick);
    consume();
    return NULL;
}

static void submit_and_wait(uint32_t put)
{
    while (hle_sem_trywait(&g_pb.kick)) {
        /* Discard kicks from before this submission. */
    }
    HleThread th;
    hle_thread_create(&th, "test-decoder", one_pass, NULL, HLE_THREAD_JOINABLE);
    write_reg(USER, 4, put);
    hle_thread_join(&th);
}

static void wait_transitions(void)
{
    hle_guestmem_init((uint8_t *)ram, sizeof(ram), 0);
    hle_barrier_init(sizeof(ram));
    hle_barrier_set_catch_up(count_store);
    hle_host_gpu_reg_set(NV_PGRAPH_FIFO, 1);
    hle_host_gpu_reg_set(NV_PFIFO_CACHE1_DMA_INSTANCE, 1);
    hle_host_gpu_reg_set(NV_PRAMIN + 16 + 4, sizeof(ram) - 1);
    write_reg(USER + 4, 4, 0);
    g_catch_up_on = true;

    for (unsigned i = 0; i < 64; i++) {
        write_reg(USER, 4, 8);
        hle_pb_kick();
    }
    puts_wait_frame(256);
    HT_CHECK(!g_pb.want_put_wait);
    for (unsigned i = 0; i < 128; i++) {
        write_reg(USER, 4, 8);
    }
    puts_wait_frame(256);
    HT_CHECK(g_pb.want_put_wait);
    consume();
    HT_EQ_U32(g_pb.p.get, 8);

    /* The guest resets GET to zero to replay a method ending at the same
     * PUT. Simulate the previous pass publishing its GET after the reset. */
    ram[0] = (1u << 18) | NV_NO_OPERATION;
    write_reg(USER + 4, 4, 0);
    hle_host_gpu_reg_set(CACHE + 4, 8);
    HlePbState saved;
    hle_pb_state_get(&saved);
    write_reg(USER + 4, 4, 8);
    hle_pb_state_set(&saved);
    g_pb.want_put_wait = true;
    submit_and_wait(8);
    HT_EQ_U32(g_pb.p.data, 1);
    HT_CHECK(g_pb.defer_copies);

    hle_pb_arm_recopied(32, 8);
    hle_mem_first_write(32, 4);
    HT_EQ_U32(stores, 0);
    puts_wait_frame(0);
    write_reg(USER, 4, 12);
    HT_CHECK(!g_pb.defer_copies);
    hle_mem_first_write(32, 4);
    HT_EQ_U32(stores, 1);

    /* A stalled submission must restore protection before the guest runs. */
    g_pb.want_put_wait = true;
    submit_and_wait(12);
    hle_pb_arm_recopied(64, 8);
    hle_host_gpu_reg_set(NV_PGRAPH_FIFO, 0);
    submit_and_wait(16);
    HT_CHECK(!g_pb.defer_copies);
    hle_mem_first_write(64, 4);
    HT_EQ_U32(stores, 2);

    hle_host_gpu_reg_set(NV_PGRAPH_FIFO, 1);
    submit_and_wait(16);
    hle_pb_arm_recopied(96, 8);
    write_reg(CACHE, 4, 20);
    HT_CHECK(!g_pb.defer_copies);
    hle_mem_first_write(96, 4);
    HT_EQ_U32(stores, 3);

    /* A full deferred table must protect each additional range immediately. */
    submit_and_wait(20);
    for (unsigned i = 0; i < ARRAY_SIZE(g_pb.deferred); i++) {
        hle_pb_arm_recopied(128 + i * 16, 8);
    }
    hle_pb_arm_recopied(4096, 8);
    hle_mem_first_write(4096, 4);
    HT_EQ_U32(stores, 4);
    write_reg(USER + 4, 4, 0);
    hle_mem_first_write(128, 4);
    HT_EQ_U32(stores, 5);
    hle_barrier_free();
    hle_guestmem_reset();
}

int main(void)
{
    nc_dev_nv2a_init(sizeof(ram));
    nc_dev_nv2a_stop();
    hle_mutex_init(&g_pb.copy_lock);
    hle_sem_init(&g_pb.kick, 0);
    hle_sem_init(&g_cu.sem, 0);
    g_pb.on = true;
    HT_RUN(register_aliases);
    HT_RUN(wait_transitions);
    hle_host_pb_mode(false);
    hle_sem_destroy(&g_cu.sem);
    hle_sem_destroy(&g_pb.kick);
    hle_mutex_destroy(&g_pb.copy_lock);
    nc_dev_nv2a_free();
    nc_mmio_reset();
    HT_DONE();
}
