#ifndef RIME_CORE_DAG_H
#define RIME_CORE_DAG_H

#include <stddef.h>

struct rime_dag_node {
	char *name;
	size_t *deps;		/* indices of nodes this node depends on */
	size_t dep_count;
	size_t dep_cap;
};

struct rime_dag {
	struct rime_dag_node *nodes;
	size_t node_count;
	size_t node_cap;
};

void rime_dag_init(struct rime_dag *dag);
void rime_dag_free(struct rime_dag *dag);

int rime_dag_add_node(struct rime_dag *dag, const char *name);
int rime_dag_add_edge(struct rime_dag *dag, const char *pkg, const char *dep);

/*
 * Computes a deterministic topological order where dependencies appear before
 * dependents. Returns 0 on success, -ELOOP on cycle (writing cycle path to
 * err if provided), or negative errno on failure.
 */
int rime_dag_toposort(const struct rime_dag *dag,
		      char ***out_order, size_t *out_count,
		      char *err, size_t err_cap);
void rime_dag_order_free(char **order, size_t count);

#endif /* RIME_CORE_DAG_H */
