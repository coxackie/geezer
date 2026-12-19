#include <glib.h>
#include <stdlib.h>
#include "json.h"

static _Thread_local GMutex *observed;
static GMutex *common_mutex;
static gboolean sampled, fail_allocation;

void __real_g_mutex_lock(GMutex *mutex);
void __wrap_g_mutex_lock(GMutex *mutex)
{
    __real_g_mutex_lock(mutex);
    observed = mutex;
}

static gpointer try_mutex(gpointer mutex)
{
    if (!g_mutex_trylock(mutex))
        return NULL;
    g_mutex_unlock(mutex);
    return GINT_TO_POINTER(TRUE);
}

/* The converter joins the observer without leaving the allocation callback.
 * No other thread can own the observed mutex, and we never try-lock it from
 * its owner (undefined for GMutex). */
static gboolean observer_can_lock(void)
{
    g_assert_nonnull(observed);
    return g_thread_join(g_thread_new("json-observer", try_mutex, observed)) != NULL;
}

static void *checked_malloc(size_t size)
{
    g_assert_false(observer_can_lock());
    if (!common_mutex)
        common_mutex = observed;
    g_assert_true(observed == common_mutex);
    sampled = TRUE;
    return fail_allocation ? NULL : malloc(size);
}

static void assert_returned_unlocked(void)
{
    g_assert_true(sampled);
    g_assert_true(observer_can_lock());
    sampled = FALSE;
    observed = NULL;
}

static gpointer check_allocation_failures(gpointer value)
{
    fail_allocation = TRUE;
    g_assert_null(geezer_json_parse("[]"));
    assert_returned_unlocked();
    g_assert_null(geezer_json_parse_document("[]", sizeof "[]"));
    assert_returned_unlocked();
    g_assert_null(geezer_json_print(value));
    assert_returned_unlocked();
    return NULL;
}

static void test_conversions(void)
{
    if (!g_test_subprocess()) {
        /* A broken adapter can deadlock before it even reaches cJSON. */
        g_test_trap_subprocess(NULL, 10 * G_TIME_SPAN_SECOND, 0);
        g_test_trap_assert_passed();
        return;
    }

    const char with_tail[] = " [ 42, true ] trailing";
    const char document[] = " [ 42, true ] \n";
    cJSON_Hooks hooks = {.malloc_fn = checked_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    cJSON *value = geezer_json_parse(with_tail);
    assert_returned_unlocked();
    g_assert_nonnull(value);
    char *text = geezer_json_print(value);
    assert_returned_unlocked();
    g_assert_cmpstr(text, ==, "[42,true]");
    cJSON_free(text);
    cJSON *strict = geezer_json_parse_document(document, sizeof document);
    assert_returned_unlocked();
    g_assert_true(cJSON_IsTrue(cJSON_GetArrayItem(strict, 1)));
    cJSON_Delete(strict);

    /* Keep the first thread alive while testing the same three entry points
     * on a second one. Only one converts at a time; hooks never change under
     * a worker, and a thread-local adapter lock cannot masquerade as shared. */
    g_thread_join(g_thread_new("json-failures", check_allocation_failures, value));
    cJSON_Delete(value);
    cJSON_InitHooks(NULL);

    g_assert_null(geezer_json_parse("["));
    g_assert_null(geezer_json_parse_document(with_tail, sizeof with_tail));
    /* The backing array still has a NUL, but it is outside the given size. */
    g_assert_null(geezer_json_parse_document(document, sizeof document - 1));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/json/conversions", test_conversions);
    return g_test_run();
}
