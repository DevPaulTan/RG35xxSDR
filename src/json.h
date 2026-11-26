/* Tiny JSON parser (DOM). Strings come out as UTF-8: \u escapes are converted,
 * raw UTF-8 bytes are kept as-is. */
#ifndef JSON_H
#define JSON_H

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;

typedef struct jnode {
    jtype t;
    char *key;   /* member name when inside an object */
    char *str;   /* J_STR */
    double num;  /* J_NUM, J_BOOL (0/1) */
    struct jnode *child, *next;
} jnode;

/* Parses one JSON value starting at s. Returns NULL on error. end (optional)
 * receives the position after the value. */
jnode *json_parse(const char *s, const char **end);
/* Same, but "\n" escapes stay line breaks (normally they become spaces). */
jnode *json_parse_ml(const char *s, const char **end);
void json_free(jnode *n);

jnode *json_get(const jnode *obj, const char *key);
const char *json_str(const jnode *obj, const char *key, const char *def);
double json_num(const jnode *obj, const char *key, double def);
int json_len(const jnode *arr);
jnode *json_at(const jnode *arr, int i);

#endif
