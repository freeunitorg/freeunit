
/*
 * Copyright (C) FreeUnit Community
 */

#ifndef _NXT_CORE_MODULE_H_INCLUDED_
#define _NXT_CORE_MODULE_H_INCLUDED_


/*
 * A core module is a shared library that has a part of unitd, built apart
 * from it.  It exports one table.  The table of every kind of module starts
 * with these members, in this order.
 */
typedef struct {
    uint32_t        version;        /* Must stay the first member. */
    uint32_t        compat_length;  /* In bytes. */
    const uint32_t  *compat;
} nxt_core_module_head_t;


/* Fails the compilation if a table type does not start with the head. */
#define nxt_core_module_table_assert(type)                                    \
    nxt_static_assert(offsetof(type, version)                                 \
                          == offsetof(nxt_core_module_head_t, version)        \
                      && offsetof(type, compat_length)                        \
                          == offsetof(nxt_core_module_head_t, compat_length)  \
                      && offsetof(type, compat)                               \
                          == offsetof(nxt_core_module_head_t, compat),        \
                      "a module table must start with the common head")


/* What unitd expects of a kind of module. */
typedef struct {
    const char      *kind;          /* For the log, such as "TLS module". */
    const char      *symbol;        /* The table that the module exports. */
    /*
     * The files of this kind in the modules directory are
     * "<prefix>*<suffix>".
     */
    const char      *prefix;
    const char      *suffix;
    /* The end of the alert about two files: how to choose one, or "". */
    const char      *hint;
    uint32_t        version;
    uint32_t        compat_length;  /* In bytes. */
    /*
     * The items that must be equal in the module and in unitd.  The first
     * one is the release.
     */
    const uint32_t  *compat;
} nxt_core_module_type_t;


/*
 * Loads the module of the modules directory and returns its table.  If
 * "name" is not NULL, the file is "<name><suffix>" and no other.  Otherwise
 * one file only must match "<prefix>*<suffix>".  Returns NULL, with an alert
 * that says why, if there is no usable module.
 */
const void *nxt_core_module_load(nxt_task_t *task,
    const nxt_core_module_type_t *type, const char *name);


#endif /* _NXT_CORE_MODULE_H_INCLUDED_ */
