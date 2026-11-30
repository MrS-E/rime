#include "core/dag.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rime_dag_init(struct rime_dag *dag)
{
	if (dag)
		memset(dag, 0, sizeof(*dag));
}

void rime_dag_free(struct rime_dag *dag)
{
	size_t i;

	if (dag) {
		for (i = 0; i < dag->node_count; i++) {
			free(dag->nodes[i].name);
			free(dag->nodes[i].deps);
		}
		free(dag->nodes);
		memset(dag, 0, sizeof(*dag));
	}
}

void rime_dag_order_free(char **order, size_t count)
{
	size_t i;

	if (order) {
		for (i = 0; i < count; i++)
			free(order[i]);
		free(order);
	}
}

static int find_node_idx(const struct rime_dag *dag, const char *name,
			 size_t *out_idx)
{
	int ret = -ENOENT;
	size_t i;

	for (i = 0; i < dag->node_count; i++) {
		if (strcmp(dag->nodes[i].name, name) == 0) {
			*out_idx = i;
			ret = 0;
			break;
		}
	}

	return ret;
}

static int ensure_node(struct rime_dag *dag, const char *name, size_t *out_idx)
{
	int ret = 0;
	size_t idx = 0;
	size_t new_cap;
	struct rime_dag_node *grown;
	char *dup;

	if (!dag || !name || name[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	if (find_node_idx(dag, name, &idx) == 0) {
		if (out_idx)
			*out_idx = idx;
		goto out;
	}

	if (dag->node_count == dag->node_cap) {
		new_cap = dag->node_cap ? dag->node_cap * 2 : 16;
		grown = realloc(dag->nodes, new_cap * sizeof(*grown));
		if (!grown) {
			ret = -ENOMEM;
			goto out;
		}
		dag->nodes = grown;
		dag->node_cap = new_cap;
	}

	dup = strdup(name);
	if (!dup) {
		ret = -ENOMEM;
		goto out;
	}

	idx = dag->node_count++;
	memset(&dag->nodes[idx], 0, sizeof(dag->nodes[idx]));
	dag->nodes[idx].name = dup;

	if (out_idx)
		*out_idx = idx;
out:
	return ret;
}

int rime_dag_add_node(struct rime_dag *dag, const char *name)
{
	return ensure_node(dag, name, NULL);
}

int rime_dag_add_edge(struct rime_dag *dag, const char *pkg, const char *dep)
{
	int ret = 0;
	size_t pkg_idx = 0;
	size_t dep_idx = 0;
	struct rime_dag_node *node;
	size_t i;
	size_t new_cap;
	size_t *grown;

	if (!dag || !pkg || pkg[0] == '\0' || !dep || dep[0] == '\0') {
		ret = -EINVAL;
		goto out;
	}

	ret = ensure_node(dag, pkg, &pkg_idx);
	if (ret < 0)
		goto out;

	ret = ensure_node(dag, dep, &dep_idx);
	if (ret < 0)
		goto out;

	node = &dag->nodes[pkg_idx];
	for (i = 0; i < node->dep_count; i++) {
		if (node->deps[i] == dep_idx)
			goto out;
	}

	if (node->dep_count == node->dep_cap) {
		new_cap = node->dep_cap ? node->dep_cap * 2 : 8;
		grown = realloc(node->deps, new_cap * sizeof(*grown));
		if (!grown) {
			ret = -ENOMEM;
			goto out;
		}
		node->deps = grown;
		node->dep_cap = new_cap;
	}

	node->deps[node->dep_count++] = dep_idx;
out:
	return ret;
}

static bool find_cycle_dfs(const struct rime_dag *dag, size_t u,
			   unsigned char *color, size_t *stack, size_t depth,
			   size_t *out_start, size_t *out_len)
{
	bool found = false;
	size_t i;
	const struct rime_dag_node *node = &dag->nodes[u];

	color[u] = 1;
	stack[depth] = u;

	for (i = 0; i < node->dep_count && !found; i++) {
		size_t v = node->deps[i];

		if (color[v] == 1) {
			size_t k;

			for (k = 0; k <= depth; k++) {
				if (stack[k] == v) {
					*out_start = k;
					*out_len = (depth - k) + 1;
					found = true;
					break;
				}
			}
		} else if (color[v] == 0) {
			found = find_cycle_dfs(dag, v, color, stack, depth + 1,
					       out_start, out_len);
		}
	}

	color[u] = 2;
	return found;
}

static void format_cycle_err(const struct rime_dag *dag, const bool *emitted,
			     char *err, size_t err_cap)
{
	unsigned char *color = NULL;
	size_t *stack = NULL;
	size_t n = dag->node_count;
	size_t start = 0;
	size_t cyc_len = 0;
	size_t i;
	size_t pos = 0;
	bool found = false;

	if (!err || err_cap == 0)
		goto out;

	snprintf(err, err_cap, "dependency cycle detected");

	color = calloc(n, sizeof(*color));
	stack = calloc(n, sizeof(*stack));
	if (!color || !stack)
		goto out_free;

	for (i = 0; i < n; i++) {
		if (emitted[i])
			color[i] = 2;
	}

	for (i = 0; i < n && !found; i++) {
		if (color[i] == 0)
			found = find_cycle_dfs(dag, i, color, stack, 0,
					       &start, &cyc_len);
	}

	if (found && cyc_len > 0) {
		int w = snprintf(err, err_cap, "dependency cycle: ");

		if (w > 0 && (size_t)w < err_cap)
			pos = (size_t)w;

		for (i = 0; i <= cyc_len && pos < err_cap; i++) {
			size_t idx = stack[start + (i % cyc_len)];

			w = snprintf(err + pos, err_cap - pos, "%s%s",
				     i > 0 ? " -> " : "",
				     dag->nodes[idx].name);
			if (w < 0 || (size_t)w >= err_cap - pos)
				break;
			pos += (size_t)w;
		}
	}

out_free:
	free(stack);
	free(color);
out:
	return;
}

int rime_dag_toposort(const struct rime_dag *dag,
		      char ***out_order, size_t *out_count,
		      char *err, size_t err_cap)
{
	int ret = 0;
	size_t n;
	size_t *indegree = NULL;
	bool *emitted = NULL;
	char **order = NULL;
	size_t done = 0;
	size_t i;
	size_t j;

	if (err && err_cap > 0)
		err[0] = '\0';

	if (!dag || !out_order || !out_count) {
		ret = -EINVAL;
		goto out;
	}

	*out_order = NULL;
	*out_count = 0;

	n = dag->node_count;
	if (n == 0)
		goto out;

	indegree = calloc(n, sizeof(*indegree));
	emitted = calloc(n, sizeof(*emitted));
	order = calloc(n, sizeof(*order));
	if (!indegree || !emitted || !order) {
		ret = -ENOMEM;
		goto out_free;
	}

	for (i = 0; i < n; i++)
		indegree[i] = dag->nodes[i].dep_count;

	while (done < n) {
		bool found_ready = false;
		size_t best = 0;

		for (i = 0; i < n; i++) {
			if (emitted[i] || indegree[i] != 0)
				continue;
			if (!found_ready ||
			    strcmp(dag->nodes[i].name,
				   dag->nodes[best].name) < 0) {
				best = i;
				found_ready = true;
			}
		}

		if (!found_ready) {
			format_cycle_err(dag, emitted, err, err_cap);
			ret = -ELOOP;
			goto out_free;
		}

		order[done] = strdup(dag->nodes[best].name);
		if (!order[done]) {
			ret = -ENOMEM;
			goto out_free;
		}
		emitted[best] = true;
		done++;

		for (i = 0; i < n; i++) {
			if (emitted[i])
				continue;
			for (j = 0; j < dag->nodes[i].dep_count; j++) {
				if (dag->nodes[i].deps[j] == best) {
					indegree[i]--;
					break;
				}
			}
		}
	}

	*out_order = order;
	*out_count = done;
	order = NULL;

out_free:
	if (order)
		rime_dag_order_free(order, done);
	free(emitted);
	free(indegree);
out:
	return ret;
}
