#include "object_store.h"

#include <math.h>
#include <string.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "json_number.h"


static int32_t object_store_geometry_json_non_negative_mm(const cJSON *item)
{
    int32_t value = 0;
    return
        cJSON_IsNumber(item) &&
        json_number_to_int32(item->valuedouble, &value) &&
        value >= 0
        ? value
        : 0;
}


/* Only session snapshots bind these ranges to these positions. Keep the
 * largest discrepancy on both ends so the compact PB2 request carries it
 * even though it does not include the original range table. */
static void check_session_ranges(const cJSON *root, const cJSON *node,
                                 const cJSON *pods, object_store_geometry_t *geometry)
{
    const cJSON *table = cJSON_GetObjectItemCaseSensitive(root, "cs_pairs");
    const cJSON *pairs = cJSON_GetObjectItemCaseSensitive(table, "pairs");
    if (!cJSON_IsArray(pairs) || !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(root, "session_id"))) return;
    const cJSON *origin = cJSON_GetObjectItemCaseSensitive(node, "provenance");
    const cJSON *source = cJSON_GetObjectItemCaseSensitive(node, "geometry_source");
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(origin, "ranging_source");
    if (source ? source->valueint != 0 : (cJSON_IsString(name) &&
        (!strcmp(name->valuestring, "MANUAL_CAL") || !strcmp(name->valuestring, "APRILTAG_LAYOUT")))) return;
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(origin, "topology_mode");
    object_store_pod_geometry_t main_node = {0};
    object_store_pod_geometry_t *by_id[OBJECT_STORE_POD_COUNT + 1] = {0};
    /* anchored describes heading, not the distance to MAIN. */
    if (!(cJSON_IsString(mode) && !strcmp(mode->valuestring, "remote_only")))
        by_id[0] = &main_node;
    for (int i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        if (!geometry->pods[i].computed) continue;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(pods, i), "node_id");
        const int index = id ? object_store_geometry_json_non_negative_mm(id) : i + 1;
        if (index > 0 && index <= OBJECT_STORE_POD_COUNT) by_id[index] = &geometry->pods[i];
    }
    const int count = cJSON_GetArraySize(pairs);
    for (int n = 0; n < count; ++n) {
        const cJSON *pair = cJSON_GetArrayItem(pairs, n);
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(pair, "valid"))) continue;
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(pair, "node_a");
        const cJSON *b = cJSON_GetObjectItemCaseSensitive(pair, "node_b");
        int32_t i, j;
        if (!cJSON_IsNumber(a) || !json_number_to_int32(a->valuedouble, &i) ||
            !cJSON_IsNumber(b) || !json_number_to_int32(b->valuedouble, &j) ||
            i < 0 || j < 0 || i > OBJECT_STORE_POD_COUNT || j > OBJECT_STORE_POD_COUNT || i == j) continue;
        const int32_t mm = object_store_geometry_json_non_negative_mm(cJSON_GetObjectItemCaseSensitive(pair, "distance_mm"));
        object_store_pod_geometry_t *p = by_id[i], *q = by_id[j];
        if (!p || !q || !mm) continue;
        const double dx = (double)p->x_mm - q->x_mm, dy = (double)p->y_mm - q->y_mm, dz = (double)p->z_mm - q->z_mm;
        const double error = fabs(sqrt(dx * dx + dy * dy + dz * dz) - mm);
        const int32_t residual = error >= INT32_MAX ? INT32_MAX : (int32_t)ceil(error);
        if (residual > p->residual_mm) p->residual_mm = residual;
        if (residual > q->residual_mm) q->residual_mm = residual;
    }
}

void object_store_geometry_from_json(
    const cJSON *root,
    object_store_geometry_t *geometry
)
{
    if (root == NULL || geometry == NULL) {
        return;
    }

    /* geometry defaults to zero/not-computed via the caller's memset; absent
     * or malformed JSON leaves it exactly there -- old objects written before
     * MAX-118 have no "geometry" key at all. */
    const cJSON *node = cJSON_GetObjectItemCaseSensitive(root, "geometry");
    if (!cJSON_IsObject(node)) {
        return;
    }

    const cJSON *anchored = cJSON_GetObjectItemCaseSensitive(node, "anchored");
    geometry->anchored = cJSON_IsTrue(anchored);

    const cJSON *pods = cJSON_GetObjectItemCaseSensitive(node, "pods");
    if (!cJSON_IsArray(pods)) {
        return;
    }

    for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) {
        const cJSON *pod = cJSON_GetArrayItem(pods, (int)i);
        if (!cJSON_IsObject(pod)) {
            continue;
        }
        const cJSON *computed = cJSON_GetObjectItemCaseSensitive(pod, "computed");
        if (!cJSON_IsTrue(computed)) {
            continue;
        }
        const cJSON *x_mm = cJSON_GetObjectItemCaseSensitive(pod, "x_mm");
        const cJSON *y_mm = cJSON_GetObjectItemCaseSensitive(pod, "y_mm");
        const cJSON *z_mm = cJSON_GetObjectItemCaseSensitive(pod, "z_mm");

        /* Validate every coordinate before touching the pod: a value that is
         * not a finite integer inside int32 must not become a position (the
         * bare cast would be undefined behaviour) nor mark the pod computed. */
        int32_t x = 0;
        int32_t y = 0;
        int32_t z = 0;
        if (
            !cJSON_IsNumber(x_mm) || !json_number_to_int32(x_mm->valuedouble, &x) ||
            !cJSON_IsNumber(y_mm) || !json_number_to_int32(y_mm->valuedouble, &y) ||
            !cJSON_IsNumber(z_mm) || !json_number_to_int32(z_mm->valuedouble, &z)
        ) {
            continue;
        }

        const cJSON *computed_at = cJSON_GetObjectItemCaseSensitive(pod, "computed_at_ms");
        uint64_t computed_at_ms = 0U;
        if (
            !cJSON_IsNumber(computed_at) ||
            !json_number_to_uint64(computed_at->valuedouble, &computed_at_ms)
        ) {
            computed_at_ms = 0U;
        }

        object_store_pod_geometry_t *target = &geometry->pods[i];
        target->leveled = cJSON_IsTrue(
            cJSON_GetObjectItemCaseSensitive(pod, "leveled")
        );
        target->x_mm = x;
        target->y_mm = y;
        target->z_mm = z;
        target->residual_mm = object_store_geometry_json_non_negative_mm(
            cJSON_GetObjectItemCaseSensitive(pod, "residual_mm")
        );
        target->uncertainty_mm = object_store_geometry_json_non_negative_mm(
            cJSON_GetObjectItemCaseSensitive(pod, "uncertainty_mm")
        );
        target->computed_at_ms = computed_at_ms;
        target->computed = true;
    }
    check_session_ranges(root, node, pods, geometry);
}
