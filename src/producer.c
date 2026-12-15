#include "kafka.h"
#include <stdlib.h>
#include <string.h>

static rd_kafka_t* l_producer_retrieve(lua_State *L)
{
    rd_kafka_t **rk = luaL_checkudata(L, 1, "kafka.producer");
    if (!*rk)
        luaL_error(L, "invalid kafka handle");
    return *rk;
}

// A message produced with a tag carries it as librdkafka's per-message opaque so the
// delivery callback can hand it back; a failed message is retained until the caller
// takes it with failed_messages(). The callback runs inside poll()/flush() on the Lua
// thread, so no locking is needed.
#define MAX_RETAINED_FAILURES 20000

typedef struct tag_s
{
    size_t len;
    char data[];
} tag_t;

typedef struct failed_s
{
    char *topic;
    tag_t *tag;
    char *payload;
    size_t payload_len;
    const char *err;
    struct failed_s *next;
} failed_t;

typedef struct state_s
{
    long failures;
    long overflow;
    size_t retained;
    failed_t *head;
    failed_t *tail;
} state_t;

static void free_failed(failed_t *f)
{
    free(f->topic);
    free(f->tag);
    free(f->payload);
    free(f);
}

static void retain_failure(state_t *st, const rd_kafka_message_t *msg)
{
    if (st->retained >= MAX_RETAINED_FAILURES)
    {
        st->overflow++;
        free(msg->_private);
        return;
    }

    failed_t *f = calloc(1, sizeof(failed_t));
    if (!f)
    {
        st->overflow++;
        free(msg->_private);
        return;
    }

    const char *topic = msg->rkt ? rd_kafka_topic_name(msg->rkt) : "";
    f->topic = strdup(topic);
    f->err = rd_kafka_err2str(msg->err);
    f->tag = (tag_t*)msg->_private;

    if (!f->tag && msg->payload)
    {
        f->payload = malloc(msg->len ? msg->len : 1);
        if (f->payload)
        {
            memcpy(f->payload, msg->payload, msg->len);
            f->payload_len = msg->len;
        }
    }

    if (st->tail)
        st->tail->next = f;
    else
        st->head = f;
    st->tail = f;
    st->retained++;
}

// dr_cb: produce()/poll() succeeding doesn't mean the broker confirmed delivery
static void l_producer_dr_cb(rd_kafka_t *rk, const rd_kafka_message_t *msg, void *opaque)
{
    (void)rk;
    state_t *st = (state_t*)opaque;
    if (msg->err == RD_KAFKA_RESP_ERR_NO_ERROR)
    {
        free(msg->_private);
        return;
    }

    st->failures++;
    retain_failure(st, msg);
}

static int l_producer_produce(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    const char *topic = luaL_checkstring(L, 2);
    size_t length = 0;
    const char *payload = luaL_checklstring(L, 3, &length);

    tag_t *tag = NULL;
    if (!lua_isnoneornil(L, 4))
    {
        size_t tag_len = 0;
        const char *tag_str = luaL_checklstring(L, 4, &tag_len);
        tag = malloc(sizeof(tag_t) + tag_len);
        if (!tag)
            return l_kafka_error(L, "out of memory");
        tag->len = tag_len;
        memcpy(tag->data, tag_str, tag_len);
    }

    rd_kafka_resp_err_t err = rd_kafka_producev(rk,
        RD_KAFKA_V_TOPIC(topic),
        RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
        RD_KAFKA_V_VALUE((void*)payload, length),
        RD_KAFKA_V_OPAQUE(tag),
        RD_KAFKA_V_END);
    if (err != RD_KAFKA_RESP_ERR_NO_ERROR)
        free(tag);
    return l_kafka_check(L, err);
}

static int l_producer_poll(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    lua_pushinteger(L, rd_kafka_poll(rk, (int)lua_tointeger(L, 2)));
    return 1;
}

static int l_producer_flush(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    return l_kafka_check(L, rd_kafka_flush(rk, (int)lua_tointeger(L, 2)));
}

// drains and resets the delivery-failure count since the last call
static int l_producer_delivery_failures(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    state_t *st = (state_t*)rd_kafka_opaque(rk);
    lua_pushinteger(L, st->failures);
    st->failures = 0;
    return 1;
}

// returns up to max (default: all) retained failed messages as an array of
// {topic=, err=, tag= | payload=} and removes them
static int l_producer_failed_messages(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    state_t *st = (state_t*)rd_kafka_opaque(rk);
    lua_Integer max = luaL_optinteger(L, 2, 0);

    lua_newtable(L);
    lua_Integer n = 0;
    while (st->head && (max <= 0 || n < max))
    {
        failed_t *f = st->head;
        st->head = f->next;
        if (!st->head)
            st->tail = NULL;
        st->retained--;

        lua_newtable(L);
        lua_pushstring(L, f->topic);
        lua_setfield(L, -2, "topic");
        lua_pushstring(L, f->err);
        lua_setfield(L, -2, "err");
        if (f->tag)
        {
            lua_pushlstring(L, f->tag->data, f->tag->len);
            lua_setfield(L, -2, "tag");
        }
        else if (f->payload)
        {
            lua_pushlstring(L, f->payload, f->payload_len);
            lua_setfield(L, -2, "payload");
        }
        lua_rawseti(L, -2, ++n);
        free_failed(f);
    }
    return 1;
}

// failed messages dropped because MAX_RETAINED_FAILURES were already retained; resets
static int l_producer_failed_overflow(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    state_t *st = (state_t*)rd_kafka_opaque(rk);
    lua_pushinteger(L, st->overflow);
    st->overflow = 0;
    return 1;
}

// fails every message still queued or in flight now and serves their delivery reports,
// so they are retained by failed_messages() instead of being lost when the producer is closed
static int l_producer_purge(lua_State *L)
{
    rd_kafka_t *rk = l_producer_retrieve(L);
    rd_kafka_resp_err_t err = rd_kafka_purge(rk, RD_KAFKA_PURGE_F_QUEUE | RD_KAFKA_PURGE_F_INFLIGHT);
    if (err == RD_KAFKA_RESP_ERR_NO_ERROR)
        rd_kafka_poll(rk, 0);
    return l_kafka_check(L, err);
}

static int l_producer_destroy(lua_State *L)
{
    rd_kafka_t **rk = luaL_checkudata(L, 1, "kafka.producer");
    if (*rk)
    {
        state_t *st = (state_t*)rd_kafka_opaque(*rk);
        // purge so the callback runs for every outstanding message and frees its tag
        rd_kafka_purge(*rk, RD_KAFKA_PURGE_F_QUEUE | RD_KAFKA_PURGE_F_INFLIGHT);
        rd_kafka_poll(*rk, 0);
        rd_kafka_destroy(*rk);
        *rk = 0;
        while (st->head)
        {
            failed_t *f = st->head;
            st->head = f->next;
            free_failed(f);
        }
        free(st);
    }
    return 0;
}

static const struct luaL_Reg funcs[] = {
        {"produce", l_producer_produce},
        {"poll", l_producer_poll},
        {"flush", l_producer_flush},
        {"delivery_failures", l_producer_delivery_failures},
        {"failed_messages", l_producer_failed_messages},
        {"failed_overflow", l_producer_failed_overflow},
        {"purge", l_producer_purge},
        {"close", l_producer_destroy},
        {NULL, NULL}
};

int l_producer_create(lua_State *L)
{
    // setup metatable
    if (luaL_newmetatable(L, "kafka.producer"))
    {
        lua_newtable(L);

        luaL_setfuncs(L, funcs, 0);
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, l_producer_destroy);
        lua_setfield(L, -2, "__gc");
    }

    // luaL_newmetatable always pushes the metatable onto the stack, even when
    // it already existed (return value 0). Without this unconditional pop, a
    // second call to l_producer_create leaves it on the stack, corrupting the
    // following lua_next() loop over the config table.
    lua_pop(L, 1);

    luaL_checktype(L, 1, LUA_TTABLE);

    // parse configuration
    rd_kafka_conf_t *conf = rd_kafka_conf_new();
    char err[512];

    lua_pushnil(L);

    while (lua_next(L, -2) != 0)
    {
        if (!lua_isstring(L, -2))
        {
            rd_kafka_conf_destroy(conf);
            return l_kafka_error(L, "key must be a string");
        }

        if (!lua_isstring(L, -1))
        {
            rd_kafka_conf_destroy(conf);
            return l_kafka_error(L, "val must be a string");
        }

        const char *key = lua_tostring(L, -2);
        const char *val = lua_tostring(L, -1);

        if (rd_kafka_conf_set(conf, key, val, err, sizeof(err)) != RD_KAFKA_CONF_OK)
        {
            rd_kafka_conf_destroy(conf);
            return l_kafka_error(L, err);
        }

        lua_pop(L, 1);
    }

    // create kafka client
    state_t *state = calloc(1, sizeof(state_t));
    rd_kafka_conf_set_opaque(conf, state);
    rd_kafka_conf_set_dr_msg_cb(conf, l_producer_dr_cb);

    rd_kafka_t *rk = rd_kafka_new(RD_KAFKA_PRODUCER, conf, err, sizeof(err));
    if (!rk)
    {
        free(state);
        rd_kafka_conf_destroy(conf);
        return l_kafka_error(L, err);
    }

    // create lua userdata
    *(rd_kafka_t**)lua_newuserdata(L, sizeof(rd_kafka_t*)) = rk;
    luaL_getmetatable(L, "kafka.producer");
    lua_setmetatable(L, -2);

    return 1;
}
