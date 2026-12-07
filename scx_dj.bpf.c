/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_dj - a sched_ext scheduler that listens to music.
 *
 * dj.py (userspace) does the audio analysis and writes a dj_state into the
 * dj_state map. This file only reads it:
 *
 *   BPM     -> time slice length (one beat / division)
 *   beat    -> every CPU preempts its current task
 *   bass    -> boosts CPU-bound tasks (ones that were preempted while runnable)
 *   treble  -> boosts interactive tasks (ones that went to sleep on their own)
 *   drop    -> all CPUs preempt at once, 1 ms slices for 2 s: the queue floods out
 *   silence -> plain FIFO, no boosts
 *
 * If anything goes wrong, the sched_ext watchdog kicks scx_dj out and the
 * kernel falls back to the default scheduler.
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

#define DSQ_VT    100	/* vtime-ordered queue, used while music plays */
#define DSQ_FIFO  101	/* plain FIFO, used during silence */

/*
 * The scx headers leave built-in DSQ IDs for scx's own loader to fill in at
 * load time. We load with plain bpftool, so pin it here (stable kernel ABI).
 */
#define DSQ_LOCAL ((1ULL << 63) | 2)	/* SCX_DSQ_LOCAL */

#define DEFAULT_SLICE_NS  (20ULL * 1000 * 1000)
#define DROP_SLICE_NS     (1ULL * 1000 * 1000)
#define DROP_LEN_NS       (2ULL * 1000 * 1000 * 1000)

/* Must match the struct.pack format in dj.py: "<QIIIIII" (32 bytes). */
struct dj_state {
	u64 slice_ns;
	u32 beat_seq;
	u32 drop_seq;
	u32 bass;	/* 0..255 */
	u32 treble;	/* 0..255 */
	u32 silent;	/* 1 = silence */
	u32 pad;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct dj_state);
} dj_state SEC(".maps");

/* Last beat/drop each CPU has reacted to. */
struct cpu_ctx {
	u32 beat_seq;
	u32 drop_seq;
};

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct cpu_ctx);
} cpu_ctxs SEC(".maps");

struct task_ctx {
	u64 vtime;		/* the task's real fairness clock; boosts never touch it */
	u64 slice_given;
	bool cpu_bound;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctxs SEC(".maps");

static u64 vtime_now;
static u64 drop_until;

static inline bool before(u64 a, u64 b)
{
	return (s64)(a - b) < 0;
}

static struct dj_state *state(void)
{
	u32 zero = 0;

	return bpf_map_lookup_elem(&dj_state, &zero);
}

static u64 cur_slice(void)
{
	struct dj_state *st = state();

	if (before(bpf_ktime_get_ns(), drop_until))
		return DROP_SLICE_NS;
	if (!st || !st->slice_ns)
		return DEFAULT_SLICE_NS;
	return st->slice_ns;
}

s32 BPF_STRUCT_OPS(dj_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (is_idle)
		scx_bpf_dsq_insert(p, DSQ_LOCAL, cur_slice(), 0);
	return cpu;
}

void BPF_STRUCT_OPS(dj_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct dj_state *st = state();
	struct task_ctx *tctx;
	u64 slice = cur_slice();
	u64 vtime, boost;

	tctx = bpf_task_storage_get(&task_ctxs, p, 0, 0);
	if (!st || st->silent || !tctx) {
		scx_bpf_dsq_insert(p, DSQ_FIFO, slice, enq_flags);
		return;
	}

	/* Don't let a long sleeper bank more than one slice of credit. */
	if (before(tctx->vtime, vtime_now - slice))
		tctx->vtime = vtime_now - slice;

	/*
	 * Bass pushes CPU hogs forward, treble pushes interactive tasks forward.
	 * The boost only changes this one queue position (at most one slice
	 * early); it is never charged back into the task's clock.
	 */
	vtime = tctx->vtime;
	if (!before(bpf_ktime_get_ns(), drop_until)) {
		boost = tctx->cpu_bound ? st->bass : st->treble;
		vtime -= slice * (boost & 0xff) / 255;
	}

	scx_bpf_dsq_insert_vtime(p, DSQ_VT, slice, vtime, enq_flags);
}

void BPF_STRUCT_OPS(dj_dispatch, s32 cpu, struct task_struct *prev)
{
	struct dj_state *st = state();
	bool silent = st && st->silent;

	/*
	 * Serve the queue that is no longer being filled first: tasks left behind
	 * when the music starts or stops get out instead of starving behind the
	 * new queue.
	 */
	if (silent) {
		if (!scx_bpf_dsq_move_to_local(DSQ_VT, 0))
			(void)scx_bpf_dsq_move_to_local(DSQ_FIFO, 0);
	} else {
		if (!scx_bpf_dsq_move_to_local(DSQ_FIFO, 0))
			(void)scx_bpf_dsq_move_to_local(DSQ_VT, 0);
	}
}

void BPF_STRUCT_OPS(dj_running, struct task_struct *p)
{
	struct task_ctx *tctx;

	tctx = bpf_task_storage_get(&task_ctxs, p, 0, 0);
	if (!tctx)
		return;

	if (before(vtime_now, tctx->vtime))
		vtime_now = tctx->vtime;
	tctx->slice_given = p->scx.slice;
}

void BPF_STRUCT_OPS(dj_stopping, struct task_struct *p, bool runnable)
{
	struct task_ctx *tctx;
	u64 used;

	tctx = bpf_task_storage_get(&task_ctxs, p, 0, 0);
	if (!tctx)
		return;

	/* Still runnable when stopped = it got preempted = it wants the CPU. */
	tctx->cpu_bound = runnable;

	used = tctx->slice_given > p->scx.slice ? tctx->slice_given - p->scx.slice : 0;
	tctx->vtime += used * 100 / p->scx.weight;
}

void BPF_STRUCT_OPS(dj_tick, struct task_struct *p)
{
	struct dj_state *st = state();
	struct cpu_ctx *cctx;
	u32 zero = 0;

	cctx = bpf_map_lookup_elem(&cpu_ctxs, &zero);
	if (!st || !cctx)
		return;

	/* The drop: preempt now and switch everyone to tiny slices for a while. */
	if (cctx->drop_seq != st->drop_seq) {
		cctx->drop_seq = st->drop_seq;
		drop_until = bpf_ktime_get_ns() + DROP_LEN_NS;
		p->scx.slice = 0;
	}

	/* On the beat: whoever is running gets cut off. */
	if (cctx->beat_seq != st->beat_seq) {
		cctx->beat_seq = st->beat_seq;
		if (!st->silent)
			p->scx.slice = 0;
	}
}

void BPF_STRUCT_OPS(dj_enable, struct task_struct *p)
{
	struct task_ctx *tctx = bpf_task_storage_get(&task_ctxs, p, 0, 0);

	if (tctx)
		tctx->vtime = vtime_now;
}

s32 BPF_STRUCT_OPS(dj_init_task, struct task_struct *p, struct scx_init_task_args *args)
{
	if (!bpf_task_storage_get(&task_ctxs, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE))
		return -ENOMEM;
	return 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(dj_init)
{
	s32 ret;

	ret = scx_bpf_create_dsq(DSQ_VT, -1);
	if (ret)
		return ret;
	return scx_bpf_create_dsq(DSQ_FIFO, -1);
}

SCX_OPS_DEFINE(dj_ops,
	       .select_cpu	= (void *)dj_select_cpu,
	       .enqueue		= (void *)dj_enqueue,
	       .dispatch	= (void *)dj_dispatch,
	       .running		= (void *)dj_running,
	       .stopping	= (void *)dj_stopping,
	       .tick		= (void *)dj_tick,
	       .enable		= (void *)dj_enable,
	       .init_task	= (void *)dj_init_task,
	       .init		= (void *)dj_init,
	       .name		= "dj");
