/*
 * Background work to the small cores (drivers/board/placement.c), against what the scheduler would be told: the calls
 * AppleCLPC makes, kept by this file.
 */
#include "fakekernel.h"

#define KERNEL 1
typedef uint8_t pset_id_t;
typedef enum { CLUSTER_TYPE_SMP, CLUSTER_TYPE_E, CLUSTER_TYPE_P } cluster_type_t;
enum { PERFCONTROL_CLASS_IDLE = 1, PERFCONTROL_CLASS_KERNEL, PERFCONTROL_CLASS_REALTIME, PERFCONTROL_CLASS_BACKGROUND, PERFCONTROL_CLASS_UTILITY,
	PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_UI, PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_USER_INITIATED, PERFCONTROL_CLASS_MAX };
#define SCHED_PERFCONTROL_PREFERRED_CLUSTER_OVERRIDE_NONE UINT32_MAX
#define SCHED_PERFCONTROL_CALLBACKS_VERSION_3 3
typedef struct { uint32_t sce_migration_weight; bool sce_migration_allowed, sce_steal_allowed; } sched_clutch_edge;
typedef struct thread_group_data { void *thread_group_data; } *thread_group_data_t;
struct sched_perfcontrol_callbacks { unsigned long version; void (*thread_group_init)(thread_group_data_t); };
void sched_perfcontrol_register_callbacks(struct sched_perfcontrol_callbacks *callbacks, unsigned long size);
void sched_perfcontrol_thread_group_preferred_clusters_set(void *group, uint32_t cluster, uint32_t instead[PERFCONTROL_CLASS_MAX], uint64_t options);
void sched_perfcontrol_edge_matrix_by_qos_set(sched_clutch_edge *edges, bool *changed, uint64_t flags, uint64_t sets, uint64_t classes);

static struct { unsigned num_cpus, num_clusters; struct { uint32_t cluster_id; cluster_type_t cluster_type; } cpus[8]; } cores;
#define ml_topology_info_t      __typeof__(cores)
#define ml_get_topology_info()  (&cores)
#include "board/placement.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

uint8_t cluster_id_to_pset_id[8] = { 1, 0 };
static void (*begins)(thread_group_data_t);
static unsigned told, across;

void
sched_perfcontrol_register_callbacks(struct sched_perfcontrol_callbacks *callbacks, unsigned long size)
{
	struct thread_group_data there_already = { &told };

	CHECK(callbacks->version == 3 && size == 0, "version %lu, %lu bytes", callbacks->version, size);
	begins = callbacks->thread_group_init;
	begins(&there_already);
}

void
sched_perfcontrol_thread_group_preferred_clusters_set(void *group, uint32_t cluster, uint32_t instead[PERFCONTROL_CLASS_MAX], uint64_t options)
{
	CHECK(group == &told && options == 0, "another group");
	CHECK(cluster == 1, "the group to cluster %u", cluster);
	for (unsigned i = 0; i < PERFCONTROL_CLASS_MAX; i++) {
		CHECK(instead[i] == (i == PERFCONTROL_CLASS_BACKGROUND ? 0 : UINT32_MAX), "class %u to %u", i, instead[i]);
	}
	told++;
}

void
sched_perfcontrol_edge_matrix_by_qos_set(sched_clutch_edge *edges, bool *changed, uint64_t flags, uint64_t sets, uint64_t classes)
{
	CHECK(begins == NULL, "groups placed before the ways between the sets are closed");
	CHECK(sets == 2 && classes == PERFCONTROL_CLASS_MAX && flags == 0, "%llu sets", (unsigned long long)sets);
	for (unsigned i = 0; i < sets * sets * classes; i++) {
		if (changed[i]) {
			const unsigned class = i % classes;

			CHECK(i / classes == 0 * 2 + 1, "from %u to %u", (unsigned)(i / classes / 2), (unsigned)(i / classes % 2));  /* (cluster 1 is set 0) */
			CHECK(!edges[i].sce_migration_allowed && !edges[i].sce_steal_allowed, "class %u may go", class);
			CHECK(class != PERFCONTROL_CLASS_REALTIME && class != PERFCONTROL_CLASS_UTILITY && class != PERFCONTROL_CLASS_BACKGROUND, "class %u", class);
			across |= 1u << class;
		}
	}
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("small_and_big\nof_one_kind\nnot_wanted\n");
		return 0;
	}
	cores.num_cpus = 7;
	cores.num_clusters = 2;
	for (unsigned i = 0; i < 7; i++) {
		cores.cpus[i].cluster_id = i < 2 || i == 3 || i == 5;
		cores.cpus[i].cluster_type = cores.cpus[i].cluster_id ? CLUSTER_TYPE_P : CLUSTER_TYPE_E;
	}
	if (strcmp(argv[1], "small_and_big") == 0) {
		struct thread_group_data next = { &told };

		CHECK(hakios_placement_init(), "not told");
		begins(&next);
		CHECK(told == 2, "%u groups", told);
		CHECK(across >> PERFCONTROL_CLASS_UI & across >> PERFCONTROL_CLASS_ABOVEUI & across >> PERFCONTROL_CLASS_USER_INITIATED & 1, "%x", across);
	} else if (strcmp(argv[1], "of_one_kind") == 0) {
		for (unsigned i = 0; i < 7; i++) {
			cores.cpus[i].cluster_type = CLUSTER_TYPE_P;
		}
		CHECK(!hakios_placement_init() && told == 0, "told with nothing small");
	} else {
		boot_args = "background_small=0";
		CHECK(!hakios_placement_init() && told == 0, "told though not wanted");
	}
	fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
	return failures != 0;
}
