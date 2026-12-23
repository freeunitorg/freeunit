
/*
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_conf.h>
#include <nxt_status.h>
#include <nxt_application.h>
#include <nxt_utf8.h>


typedef struct {
    const char        *name;
    const char        *type;
    const char        *help;
    size_t            offset;       /* uint32_t in nxt_status_app_t */
} nxt_status_app_metric_t;


typedef struct {
    const char        *name;
    const char        *type;
    const char        *help;
    uint64_t          value;
    nxt_bool_t        skip;
} nxt_status_metric_t;


static nxt_int_t nxt_status_label(nxt_mp_t *mp, nxt_str_t *dst,
    const nxt_str_t *src);


/*
 * The names are an interface: monitoring rules refer to them.  Add a metric
 * rather than rename one or change what it counts.
 */

static const nxt_status_app_metric_t  nxt_status_app_metrics[] = {
    { "unit_application_requests_active", "gauge",
      "Requests of the application in progress.",
      offsetof(nxt_status_app_t, active_requests) },

    { "unit_application_processes_running", "gauge",
      "Running processes of the application, idle ones included.",
      offsetof(nxt_status_app_t, processes) },

    { "unit_application_processes_starting", "gauge",
      "Processes of the application that are being started.",
      offsetof(nxt_status_app_t, pending_processes) },

    { "unit_application_processes_idle", "gauge",
      "Idle processes of the application.",
      offsetof(nxt_status_app_t, idle_processes) },

    { "unit_application_processes_unaccounted", "gauge",
      "The \"unaccounted\" processes of /status.",
      offsetof(nxt_status_app_t, unaccounted_processes) },

    { "unit_application_processes_detached", "gauge",
      "The \"detached\" processes of /status.",
      offsetof(nxt_status_app_t, detached_processes) },
};


nxt_conf_value_t *
nxt_status_get(nxt_status_report_t *report, nxt_mp_t *mp, nxt_bool_t paths)
{
    size_t                 i, nr_langs;
    uint16_t               lang_cnts[NXT_APP_UNKNOWN] = { 1 };
    uint32_t               idx = 0;
    nxt_str_t              name;
    nxt_int_t              ret;
    nxt_array_t            *langs;
    nxt_thread_t           *thr;
    nxt_app_type_t         type, prev_type;
    nxt_status_app_t       *app;
    nxt_conf_value_t       *status, *obj, *mods, *apps, *app_obj, *mod_obj;
    nxt_app_lang_module_t  *modules;

    static const nxt_str_t  modules_str = nxt_string("modules");
    static const nxt_str_t  version_str = nxt_string("version");
    static const nxt_str_t  lib_str = nxt_string("lib");
    static const nxt_str_t  conns_str = nxt_string("connections");
    static const nxt_str_t  acc_str = nxt_string("accepted");
    static const nxt_str_t  active_str = nxt_string("active");
    static const nxt_str_t  idle_str = nxt_string("idle");
    static const nxt_str_t  closed_str = nxt_string("closed");
    static const nxt_str_t  reqs_str = nxt_string("requests");
    static const nxt_str_t  total_str = nxt_string("total");
    static const nxt_str_t  apps_str = nxt_string("applications");
    static const nxt_str_t  access_log_str = nxt_string("access_log");
    static const nxt_str_t  lost_str = nxt_string("lost");
    static const nxt_str_t  path_str = nxt_string("path");
    static const nxt_str_t  telemetry_str = nxt_string("telemetry");
    static const nxt_str_t  spans_str = nxt_string("spans");
    static const nxt_str_t  exported_str = nxt_string("exported");
    static const nxt_str_t  failed_str = nxt_string("failed");
    static const nxt_str_t  procs_str = nxt_string("processes");
    static const nxt_str_t  run_str = nxt_string("running");
    static const nxt_str_t  start_str = nxt_string("starting");
    static const nxt_str_t  unacc_str = nxt_string("unaccounted");
    static const nxt_str_t  detached_str = nxt_string("detached");

    /*
     * modules, connections, requests, applications -- plus "telemetry" when
     * OTel is built in and currently configured, and "access_log" when the
     * configuration has an access log.  Both are omitted rather than zeroed
     * otherwise, so a build or a configuration without them reports exactly
     * what it did before.
     */
    status = nxt_conf_create_object(mp, 4
                                    + (report->otel_configured != 0)
                                    + (report->access_log_configured != 0));
    if (nxt_slow_path(status == NULL)) {
        return NULL;
    }

    thr = nxt_thread();
    langs = thr->runtime->languages;

    modules = langs->elts;
    /*
     * We need to count the number of unique languages to correctly
     * allocate the below mods object.
     *
     * We also need to count how many of each language.
     *
     * Start by skipping past NXT_APP_EXTERNAL which is always the
     * first entry.
     */
    for (i = 1, nr_langs = 0, prev_type = NXT_APP_UNKNOWN; i < langs->nelts;
         i++)
    {
        type = modules[i].type;

        lang_cnts[type]++;

        if (type == prev_type) {
            continue;
        }

        nr_langs++;
        prev_type = type;
    }

    mods = nxt_conf_create_object(mp, nr_langs);
    if (nxt_slow_path(mods == NULL)) {
        return NULL;
    }

    nxt_conf_set_member(status, &modules_str, mods, idx++);

    i = 1;
    obj = mod_obj = NULL;
    prev_type = NXT_APP_UNKNOWN;
    for (size_t l = 0, a = 0; i < langs->nelts; i++) {
        nxt_str_t  item, mod_name;

        type = modules[i].type;
        if (type != prev_type) {
            a = 0;

            if (lang_cnts[type] == 1) {
                mod_obj = nxt_conf_create_object(mp, 1 + (paths != 0));
                obj = mod_obj;
            } else {
                mod_obj = nxt_conf_create_array(mp, lang_cnts[type]);
            }

            if (nxt_slow_path(mod_obj == NULL)) {
                return NULL;
            }

            mod_name.start = (u_char *)modules[i].name;
            mod_name.length = strlen(modules[i].name);
            nxt_conf_set_member(mods, &mod_name, mod_obj, l++);
        }

        if (lang_cnts[type] > 1) {
            obj = nxt_conf_create_object(mp, 1 + (paths != 0));
            if (nxt_slow_path(obj == NULL)) {
                return NULL;
            }

            nxt_conf_set_element(mod_obj, a++, obj);
        }

        item.start = modules[i].version;
        item.length = nxt_strlen(modules[i].version);
        nxt_conf_set_member_string(obj, &version_str, &item, 0);

        if (paths) {
            item.start = (u_char *)modules[i].file;
            item.length = strlen(modules[i].file);
            nxt_conf_set_member_string(obj, &lib_str, &item, 1);
        }

        prev_type = type;
    }

    obj = nxt_conf_create_object(mp, 4);
    if (nxt_slow_path(obj == NULL)) {
        return NULL;
    }

    nxt_conf_set_member(status, &conns_str, obj, idx++);

    nxt_conf_set_member_integer(obj, &acc_str, report->accepted_conns, 0);
    nxt_conf_set_member_integer(obj, &active_str, report->accepted_conns
                                                  - report->closed_conns
                                                  - report->idle_conns, 1);
    nxt_conf_set_member_integer(obj, &idle_str, report->idle_conns, 2);
    nxt_conf_set_member_integer(obj, &closed_str, report->closed_conns, 3);

    obj = nxt_conf_create_object(mp, 1);
    if (nxt_slow_path(obj == NULL)) {
        return NULL;
    }

    nxt_conf_set_member(status, &reqs_str, obj, idx++);

    nxt_conf_set_member_integer(obj, &total_str, report->requests, 0);

    if (report->access_log_configured) {
        obj = nxt_conf_create_object(mp, 1 + (paths != 0));
        if (nxt_slow_path(obj == NULL)) {
            return NULL;
        }

        nxt_conf_set_member(status, &access_log_str, obj, idx++);

        nxt_conf_set_member_integer(obj, &lost_str,
                                    (int64_t) report->access_log_lost, 0);
    }

    if (report->access_log_configured && paths) {
        nxt_str_t  path;

        path.length = report->access_log_path.length;
        path.start = nxt_pointer_to(report,
                                    (uintptr_t) report->access_log_path.start);

        /*
         * A log path is a byte string on Linux and is not required to be
         * UTF-8, while the status response is JSON.  Show the path with one
         * U+FFFD per invalid byte; GET /config keeps the exact bytes.
         */

        ret = nxt_utf8_sanitize(mp, &path, &path);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }

        ret = nxt_conf_set_member_string_dup(obj, mp, &path_str, &path, 1);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }
    }

    if (report->otel_configured) {
        nxt_conf_value_t  *spans;

        /*
         * "is my telemetry reaching the collector?" needs both halves: a
         * failure count alone cannot tell a healthy pipeline from one that
         * has never exported anything.  Both are cumulative since the live
         * tracer provider was installed, so a telemetry reconfiguration
         * restarts them.
         */
        obj = nxt_conf_create_object(mp, 1);
        if (nxt_slow_path(obj == NULL)) {
            return NULL;
        }

        nxt_conf_set_member(status, &telemetry_str, obj, idx++);

        spans = nxt_conf_create_object(mp, 2);
        if (nxt_slow_path(spans == NULL)) {
            return NULL;
        }

        nxt_conf_set_member(obj, &spans_str, spans, 0);

        nxt_conf_set_member_integer(spans, &exported_str,
                                    report->otel_spans_exported, 0);
        nxt_conf_set_member_integer(spans, &failed_str,
                                    report->otel_spans_failed, 1);
    }

    apps = nxt_conf_create_object(mp, report->apps_count);
    if (nxt_slow_path(apps == NULL)) {
        return NULL;
    }

    nxt_conf_set_member(status, &apps_str, apps, idx++);

    for (i = 0; i < report->apps_count; i++) {
        app = &report->apps[i];

        app_obj = nxt_conf_create_object(mp, 2);
        if (nxt_slow_path(app_obj == NULL)) {
            return NULL;
        }

        name.length = app->name.length;
        name.start = nxt_pointer_to(report, (uintptr_t) app->name.start);

        ret = nxt_conf_set_member_dup(apps, mp, &name, app_obj, i);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }

        obj = nxt_conf_create_object(mp, 5);
        if (nxt_slow_path(obj == NULL)) {
            return NULL;
        }

        nxt_conf_set_member(app_obj, &procs_str, obj, 0);

        nxt_conf_set_member_integer(obj, &run_str, app->processes, 0);
        nxt_conf_set_member_integer(obj, &start_str, app->pending_processes, 1);
        nxt_conf_set_member_integer(obj, &unacc_str,
                                    app->unaccounted_processes, 2);
        nxt_conf_set_member_integer(obj, &idle_str, app->idle_processes, 3);
        nxt_conf_set_member_integer(obj, &detached_str,
                                    app->detached_processes, 4);

        obj = nxt_conf_create_object(mp, 1);
        if (nxt_slow_path(obj == NULL)) {
            return NULL;
        }

        nxt_conf_set_member(app_obj, &reqs_str, obj, 1);

        nxt_conf_set_member_integer(obj, &active_str, app->active_requests, 0);
    }

    return status;
}


/*
 * Escapes a label value: "\\", "\"" and the line feed.  A byte that is not
 * valid UTF-8 becomes U+FFFD, because Prometheus rejects the whole page for
 * one invalid label.
 */

static nxt_int_t
nxt_status_label(nxt_mp_t *mp, nxt_str_t *dst, const nxt_str_t *src)
{
    u_char      c, *p;
    size_t      i;
    nxt_str_t   str;

    if (nxt_slow_path(nxt_utf8_sanitize(mp, &str, src) != NXT_OK)) {
        return NXT_ERROR;
    }

    /* The "+ 1" is for an empty name. */
    p = nxt_mp_nget(mp, str.length * 2 + 1);
    if (nxt_slow_path(p == NULL)) {
        return NXT_ERROR;
    }

    dst->start = p;

    for (i = 0; i < str.length; i++) {
        c = str.start[i];

        if (c == '\\' || c == '"' || c == '\n') {
            *p++ = '\\';
            c = (c == '\n') ? 'n' : c;
        }

        *p++ = c;
    }

    dst->length = p - dst->start;

    return NXT_OK;
}


#define NXT_STATUS_HEAD      "# HELP %s %s\n# TYPE %s %s\n"
#define NXT_STATUS_VALUE     "%s %uL\n"
#define NXT_STATUS_APP       "%s{application=\"%V\"} %uD\n"
#define NXT_STATUS_BUILD     "unit_build_info{version=\"" NXT_VERSION "\"} 1\n"
#define NXT_STATUS_MODULE                                                     \
    "unit_module_info{module=\"%V\",version=\"%V\"} 1\n"


nxt_buf_t *
nxt_status_metrics(nxt_status_report_t *report, nxt_mp_t *mp)
{
    u_char                         *p, *end;
    size_t                         size, names;
    uint64_t                       busy, closed;
    nxt_buf_t                      *b;
    nxt_str_t                      str, *apps, *mods;
    nxt_uint_t                     i, k, nmods;
    nxt_array_t                    *langs;
    nxt_thread_t                   *thr;
    nxt_status_app_t               *app;
    nxt_app_lang_module_t          *modules;
    const nxt_status_metric_t      *m;
    const nxt_status_app_metric_t  *am;

    static const char  build[] = "unit_build_info";
    static const char  build_help[] = "The version of the server.";
    static const char  module[] = "unit_module_info";
    static const char  module_help[] = "A loaded language module.";
    static const char  gauge[] = "gauge";

    /*
     * The counters are read one by one while they change, so the difference
     * can be below zero for a moment.
     */
    closed = report->closed_conns + report->idle_conns;
    busy = (report->accepted_conns > closed) ? report->accepted_conns - closed
                                             : 0;

    const nxt_status_metric_t  metrics[] = {
        { "unit_connections_accepted_total", "counter",
          "Accepted client connections.", report->accepted_conns, 0 },

        { "unit_connections_closed_total", "counter",
          "Closed client connections.", report->closed_conns, 0 },

        { "unit_connections_active", gauge,
          "Client connections that are not idle.", busy, 0 },

        { "unit_connections_idle", gauge,
          "Idle client connections.", report->idle_conns, 0 },

        { "unit_requests_total", "counter",
          "Client requests.", report->requests, 0 },

        { "unit_access_log_lost_records_total", "counter",
          "Access log records that were not written.",
          report->access_log_lost, !report->access_log_configured },

        { "unit_telemetry_spans_exported_total", "counter",
          "OpenTelemetry spans that were exported.",
          report->otel_spans_exported, !report->otel_configured },

        { "unit_telemetry_spans_failed_total", "counter",
          "OpenTelemetry spans that failed to export.",
          report->otel_spans_failed, !report->otel_configured },
    };

    /* The labels.  The first language is NXT_APP_EXTERNAL, not a module. */

    thr = nxt_thread();
    langs = thr->runtime->languages;
    modules = langs->elts;
    nmods = (langs->nelts > 1) ? langs->nelts - 1 : 0;

    apps = nxt_mp_get(mp, (report->apps_count + nmods * 2 + 1)
                          * sizeof(nxt_str_t));
    if (nxt_slow_path(apps == NULL)) {
        return NULL;
    }

    mods = apps + report->apps_count;
    names = 0;

    for (i = 0; i < report->apps_count; i++) {
        app = &report->apps[i];

        str.length = app->name.length;
        str.start = nxt_pointer_to(report, (uintptr_t) app->name.start);

        if (nxt_slow_path(nxt_status_label(mp, &apps[i], &str) != NXT_OK)) {
            return NULL;
        }

        names += apps[i].length;
    }

    /* The size, with the format strings counted whole. */

    size = 2 * nxt_length(NXT_STATUS_HEAD)
           + 2 * (nxt_length(build) + nxt_length(module) + nxt_length(gauge))
           + nxt_length(build_help) + nxt_length(module_help)
           + nxt_length(NXT_STATUS_BUILD);

    for (i = 0; i < nmods; i++) {
        str.start = (u_char *) modules[i + 1].name;
        str.length = nxt_strlen(modules[i + 1].name);

        if (nxt_slow_path(nxt_status_label(mp, &mods[i * 2], &str)
                          != NXT_OK))
        {
            return NULL;
        }

        str.start = modules[i + 1].version;
        str.length = nxt_strlen(modules[i + 1].version);

        if (nxt_slow_path(nxt_status_label(mp, &mods[i * 2 + 1], &str)
                          != NXT_OK))
        {
            return NULL;
        }

        size += nxt_length(NXT_STATUS_MODULE) + mods[i * 2].length
                + mods[i * 2 + 1].length;
    }

    for (i = 0; i < nxt_nitems(metrics); i++) {
        m = &metrics[i];

        size += nxt_length(NXT_STATUS_HEAD) + nxt_length(NXT_STATUS_VALUE)
                + 3 * nxt_strlen(m->name) + nxt_strlen(m->type)
                + nxt_strlen(m->help) + NXT_INT64_T_LEN;
    }

    for (k = 0; k < nxt_nitems(nxt_status_app_metrics); k++) {
        am = &nxt_status_app_metrics[k];

        size += nxt_length(NXT_STATUS_HEAD) + 2 * nxt_strlen(am->name)
                + nxt_strlen(am->type) + nxt_strlen(am->help) + names
                + report->apps_count * (nxt_length(NXT_STATUS_APP)
                                        + nxt_strlen(am->name)
                                        + NXT_INT64_T_LEN);
    }

    b = nxt_buf_mem_alloc(mp, size, 0);
    if (nxt_slow_path(b == NULL)) {
        return NULL;
    }

    p = b->mem.free;
    end = b->mem.end;

    p = nxt_sprintf(p, end, NXT_STATUS_HEAD, build, build_help, build, gauge);
    p = nxt_sprintf(p, end, NXT_STATUS_BUILD);

    if (nmods != 0) {
        p = nxt_sprintf(p, end, NXT_STATUS_HEAD, module, module_help, module,
                        gauge);
    }

    for (i = 0; i < nmods; i++) {
        p = nxt_sprintf(p, end, NXT_STATUS_MODULE, &mods[i * 2],
                        &mods[i * 2 + 1]);
    }

    for (i = 0; i < nxt_nitems(metrics); i++) {
        m = &metrics[i];

        if (m->skip) {
            continue;
        }

        p = nxt_sprintf(p, end, NXT_STATUS_HEAD, m->name, m->help, m->name,
                        m->type);
        p = nxt_sprintf(p, end, NXT_STATUS_VALUE, m->name, m->value);
    }

    /* All samples of a metric have to stand together. */

    for (k = 0; k < nxt_nitems(nxt_status_app_metrics); k++) {
        am = &nxt_status_app_metrics[k];

        if (report->apps_count == 0) {
            break;
        }

        p = nxt_sprintf(p, end, NXT_STATUS_HEAD, am->name, am->help, am->name,
                        am->type);

        for (i = 0; i < report->apps_count; i++) {
            p = nxt_sprintf(p, end, NXT_STATUS_APP, am->name, &apps[i],
                            *(uint32_t *) nxt_pointer_to(&report->apps[i],
                                                         am->offset));
        }
    }

    b->mem.free = p;

    return b;
}
