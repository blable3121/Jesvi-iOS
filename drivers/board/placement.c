/*
 * Which kind of core a thread's work goes to, on a phone with small cores and big ones: what Apple's performance
 * controller (AppleCLPC, a kext for its own phones) tells the scheduler, by the calls XNU has for it.
 *
 * Left alone, XNU's Edge scheduler takes the big cores for everything until they are all taken: the indexing, the icons
 * made ahead, the suggestions' learning -- work at background priority, four threads of it at a time -- ran on two and three
 * of the four fast cores of an Exynos 990 while an application opened, and the small ones had nothing to do for three
 * quarters of the time. That is a hot phone, and caches full of somebody else's data for the interface's threads.
 *
 * So, for every thread group there is and every one to come: its background threads to the small cores and nowhere else
 * (the scheduler lets none go from there to the big ones), all others to the big ones. And of those, only utility work may
 * go to a small core when the big ones are busy: a frame's work does not get done in time there.
 *
 * Boot-arg background_small=0: not, and the small cores are parked while the big ones have room (cpufreq.c).
 */
#include <kern/kern_types.h>
#include <kern/thread_group.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "board.h"
#include "log.h"

extern uint8_t cluster_id_to_pset_id[];         /* osfmk/kern/processor.h, for its own */

#define SETS_MOST       8
static uint32_t big_cluster, small_cluster;

static void
group_begins(thread_group_data_t group)
{
	uint32_t instead[PERFCONTROL_CLASS_MAX];

	for (uint32_t i = 0; i < PERFCONTROL_CLASS_MAX; i++) {
		instead[i] = SCHED_PERFCONTROL_PREFERRED_CLUSTER_OVERRIDE_NONE;
	}
	instead[PERFCONTROL_CLASS_BACKGROUND] = small_cluster;
	sched_perfcontrol_thread_group_preferred_clusters_set(group->thread_group_data, big_cluster, instead, 0);
}

/* true: the scheduler has been told, and wants all the cores there are */
bool
hakios_placement_init(void)
{
	static struct sched_perfcontrol_callbacks callbacks = {
		.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_3,
		.thread_group_init = group_begins,
	};
	static sched_clutch_edge edges[SETS_MOST * SETS_MOST * PERFCONTROL_CLASS_MAX];
	static bool changed[SETS_MOST * SETS_MOST * PERFCONTROL_CLASS_MAX];
	const ml_topology_info_t *topology = ml_get_topology_info();
	const uint32_t sets = topology->num_clusters;
	uint32_t on = 1, big = ~0u, small = ~0u;

	PE_parse_boot_argn("background_small", &on, sizeof(on));
	for (uint32_t i = 0; i < topology->num_cpus; i++) {
		if (topology->cpus[i].cluster_type == CLUSTER_TYPE_E) {
			small = topology->cpus[i].cluster_id;
		} else if (topology->cpus[i].cluster_type == CLUSTER_TYPE_P) {
			big = topology->cpus[i].cluster_id;
		}
	}
	if (on == 0 || small == ~0u || big == ~0u || sets != 2) {
		return false;
	}
	big_cluster = big;
	small_cluster = small;
	for (uint32_t class = 0; class < PERFCONTROL_CLASS_MAX; class++) {
		const uint32_t edge = (cluster_id_to_pset_id[big] * sets + cluster_id_to_pset_id[small]) * PERFCONTROL_CLASS_MAX + class;

		/* (the real-time threads' has another table, which lets none across already) */
		if (class != PERFCONTROL_CLASS_REALTIME && class != PERFCONTROL_CLASS_UTILITY && class != PERFCONTROL_CLASS_BACKGROUND) {
			changed[edge] = true;           /* (to all zeroes: no thread moved, none taken) */
		}
	}
	sched_perfcontrol_edge_matrix_by_qos_set(edges, changed, 0, sets, PERFCONTROL_CLASS_MAX);
	sched_perfcontrol_register_callbacks(&callbacks, 0);
	hakios_say("placement: background work to the small cores (cluster %u), the rest to the big ones (%u)\n", small, big);
	return true;
}
