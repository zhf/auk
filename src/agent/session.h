#ifndef AUK_AGENT_SESSION_H
#define AUK_AGENT_SESSION_H

/* A declaration and its good and rejected records form one immutable file. */
typedef struct {
    uint64_t device, inode, bytes;
    int64_t modified, nanos;
    char path[AUK_NAME + 10], null_token[128];
    uint8_t dates[AUK_FIELDS];
    char thousands;
} ag_rule;
enum { AG_ISO = 1, AG_DMY = 2 };
uint64_t ag_now_ms(void);
auk_status ag_isolated(agent *, auk_status (*)(agent *, int, void *), void *);
auk_status ag_session_open(agent *);
void ag_session_close(agent *);
auk_status ag_publish(agent *);
auk_status ag_discover_kept(agent *);
bool ag_wanted(const auk_agent_request *, const char *);
void ag_describe_kept(json *, const table_info *);
bool ag_overrides(const table_info *);
auk_status ag_profile(agent *, table_info *);
bool ag_name(const char *);
auk_status ag_begin_keep(agent *, const auk_schema *, const ag_rule *);
auk_status ag_save_row(agent *, const cell *, bool);
auk_status ag_table(agent *);
auk_status ag_forget(agent *);
auk_status ag_export(agent *);
auk_status ag_begin_export(agent *, const char *);
auk_status ag_bytes(agent *, const void *, size_t);
uint64_t ag_position(agent *);
auk_status ag_read_result(agent *, const char *, auk_output **);
#endif
