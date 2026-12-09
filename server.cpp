#include <vector>
#include <string>
#include <variant>

#include <string.h>
#include <assert.h>

#include <sys/socket.h>
#include <sys/poll.h>
#include <fcntl.h>
#include <netinet/ip.h>
#include <unistd.h>

#include "hashtable.h"
#include "util.h"
#include "zset.h"
#include "dll.h"
#include "minheap.h"
#include "thread_pool.h"

#include <iostream>
#include <time.h>

using namespace std;
const int PORT_NO = 6969;
const size_t k_max_msg = 32 << 20; // likely larger than the kernel buffer
const size_t max_nsts = 3;
const int k_idle_timeout_ms = 5000;

#define container_of(ptr, T, member) \
    ((T *)((char *)ptr - offsetof(T, member)))

enum
{
    T_INIT = 0,
    T_STR = 1,  // string
    T_ZSET = 2, // sorted set
};

struct Buffer
{
    vector<uint8_t> arr;
    size_t data_begin = 0;
    size_t data_end = 0;
    bool empty() { return (data_begin == data_end); }
    size_t size() { return (data_end - data_begin); }
};

struct Conn
{
    int fd = -1;
    bool want_read = false;
    bool want_write = false;
    bool want_close = false;

    Buffer *incoming_buffer = new Buffer();

    Buffer *outgoing_buffer = new Buffer();

    DLL_node node;
    time_t last_req_ms = 0;
    time_t last_read_ms = 0;
    time_t last_write_ms = 0;

    ~Conn() // prevent memory leaks
    {
        delete incoming_buffer;
        delete outgoing_buffer;
    }
};

static struct
{
    HMap db; // top-level hashtable
    DLL_node head;
    vector<Conn *> fd2conn;           // map fd to Conn object
    vector<HeapNode> heap_arr = {{}}; // 1 dummy node
    thread_pool tp;
} g_data;

struct Entry
{
    struct HNode node; // hashtable node
    string key;

    uint32_t type = 0;
    std::variant<std::string, ZSet> val;
    size_t idx = -1; // index in g_data::heap_arr, idx = -1 refers to no ttl set
};

time_t get_monotonic_ms()
{
    timespec obj = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &obj);
    return (obj.tv_sec * 1000 + obj.tv_nsec / 1000 / 1000);
}

uint32_t get_next_ms()
{
    time_t curr_ms = get_monotonic_ms();
    uint64_t next_ms = UINT64_MAX;
    if (!DLL_is_empty(&g_data.head))
    {

        DLL_node *node = g_data.head.next;
        Conn *conn = container_of(node, Conn, node);

        next_ms = conn->last_req_ms + k_idle_timeout_ms;
    }
    if (g_data.heap_arr.size() > 1)
    { // atleast one ttl entry is there
        next_ms = (g_data.heap_arr[1].val < next_ms) ? g_data.heap_arr[1].val : next_ms;
    }
    return (next_ms == UINT64_MAX ? -1 : next_ms - curr_ms);
}

// error code for TAG_ERR
enum
{
    ERR_UNKNOWN = 1, // unknown command
    ERR_TOO_BIG = 2, // response too big
    ERR_WRONG_ARG = 3,
};

enum
{
    TAG_NIL = 0, // nil
    TAG_ERR = 1, // error code + msg
    TAG_STR = 2, // string
    TAG_INT = 3, // int64
    TAG_DBL = 4, // double
    TAG_ARR = 5, // array
};

static void die(string message)
{
    fprintf(stderr, "[%d] %s \n", errno, message.c_str());
    abort();
}

static void msg_err(string message)
{
    fprintf(stderr, "[%d] %s", errno, message.c_str());
}

static void fd_set_nb(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static void buf_consume(Buffer *buffer, size_t sz)
{
    buffer->data_begin += sz;
    if (buffer->data_begin >= buffer->data_end)
    {
        buffer->data_begin = 0;
        buffer->data_end = 0;
        buffer->arr.clear();
    }
}

static void buf_append(Buffer *buffer, const uint8_t *to_append, size_t sz)
{
    buffer->arr.insert(buffer->arr.end(), to_append, to_append + sz);
    buffer->data_end += sz;
}

static Conn *handle_accept(int fd)
{
    struct sockaddr_in client = {};
    socklen_t sz = sizeof(client);
    int conn_fd = accept(fd, (struct sockaddr *)&client, &sz);

    if (conn_fd < 0)
        return NULL;

    uint32_t ip = client.sin_addr.s_addr;
    fprintf(stderr, "new client from %u.%u.%u.%u: %u\n",
            ip & 255, (ip >> 8) & 255, (ip >> 16) & 255, ip >> 24,
            ntohs(client.sin_port));

    fd_set_nb(conn_fd);
    Conn *conn = new Conn();

    conn->fd = conn_fd;
    conn->want_read = true;

    DLL_insert_en(&(g_data.head), &(conn->node));
    conn->last_req_ms = get_monotonic_ms();

    return conn;
}

static void parse_req(const Conn *conn, vector<string> &cmd)
{
    Buffer *buffer = conn->incoming_buffer;

    int32_t total_len;
    uint8_t *curr = buffer->arr.data() + buffer->data_begin;
    memcpy(&total_len, curr, 4);

    uint8_t *en = curr + 4 + total_len;
    curr += 4;

    while (curr != en)
    {
        uint32_t len;
        memcpy(&len, curr, 4);

        curr += 4;
        string str(reinterpret_cast<const char *>(curr),
                   reinterpret_cast<const char *>(curr + len));

        cmd.push_back(str);
        curr += len;
    }
}

// a helper structure for the hashtable lookup ie. no need to create a temporary entry object
struct LookupKey
{
    struct HNode node; // hashtable node
    string str;
};

bool eq(HNode *n1, HNode *n2)
{
    Entry *e1 = container_of(n1, Entry, node);
    Entry *e2 = container_of(n2, Entry, node);
    return (e1->key == e2->key);
}

static void out_nil(Buffer *out)
{
    uint8_t tag = static_cast<uint8_t>(TAG_NIL);
    buf_append(out, &tag, 1);
}

static void out_err(Buffer *out, uint8_t ERR_CODE, const string &res)
{
    uint8_t tag = static_cast<uint8_t>(TAG_ERR);
    buf_append(out, &tag, 1);
    buf_append(out, &ERR_CODE, 1);

    size_t len = res.length();
    buf_append(out, (uint8_t *)&len, 4);
    buf_append(out, (const uint8_t *)res.data(), res.length());
}

static void out_str(Buffer *out, const uint8_t *str, size_t sz)
{
    uint8_t tag = static_cast<uint8_t>(TAG_STR);

    buf_append(out, &tag, 1);
    buf_append(out, (uint8_t *)&sz, 4);
    buf_append(out, str, sz);
}

static void out_int(Buffer *out, int64_t val)
{
    uint8_t tag = static_cast<uint8_t>(TAG_INT);
    buf_append(out, &tag, 1);
    buf_append(out, (uint8_t *)&val, 8); // sending 64bit int
}

static void out_dbl(Buffer *out, double val)
{
    uint8_t tag = static_cast<uint8_t>(TAG_DBL);
    buf_append(out, &tag, 1);
    buf_append(out, (uint8_t *)&val, 8); // sending 64bit int
}

static void out_arr(Buffer *out, uint32_t sz)
{
    uint8_t tag = static_cast<uint8_t>(TAG_ARR);
    buf_append(out, &tag, 1);
    buf_append(out, (uint8_t *)&sz, 4);
}

void cb_keys(void *buffer, HNode *hnode)
{ // callback fxn
    Buffer *out = (Buffer *)buffer;
    Entry *entry = container_of(hnode, Entry, node);
    string _k = entry->key;
    out_str(out, (uint8_t *)_k.data(), _k.length());
}

void destroy_conn(Conn *conn)
{
    DLL_detatch(&conn->node);
    g_data.fd2conn[conn->fd] = NULL;
    close(conn->fd);
    delete conn;
    fprintf(stderr, "client closed \n");
}

void thread_del_entry(void *_addr_)
{
    Entry *entry = (Entry *)_addr_;
    zset_clear(&get<ZSet>(entry->val));
    delete entry;
}

void del_entry(Entry *entry)
{
    if (entry == NULL)
        return;

    if (entry->type == T_ZSET)
    {
        ZSet *zset = &get<ZSet>(entry->val);
        size_t sz = hm_size(&zset->hmap);

        size_t max_sync_size = 1000; // if sz <= max_sync_size no need to invoke another thread
        if (sz > max_sync_size)
        {
            return thread_pool_queue(&g_data.tp, &thread_del_entry, (void *)entry);
        }
        zset_clear(zset);
    }
    delete entry;
}

void remove_idle()
{
    time_t curr_t = get_monotonic_ms();
    while (!DLL_is_empty(&g_data.head))
    {
        DLL_node *node = g_data.head.next;
        Conn *conn = container_of(node, Conn, node);

        time_t last_req_ms = conn->last_req_ms;
        if (curr_t - last_req_ms <= k_idle_timeout_ms)
            break;
        destroy_conn(conn);
    }
}

void remove_exp_entries()
{
    vector<HeapNode> &heap_arr = g_data.heap_arr;
    size_t sz = heap_arr.size();

    uint64_t curr_time = static_cast<uint64_t>(get_monotonic_ms());

    // limiting no of iterations
    const size_t k_max_works = 2000;
    size_t it = 0;
    while (sz > 1 && it++ < k_max_works)
    {
        uint64_t exp_time = heap_arr[1].val;
        if (curr_time > exp_time)
        {
            HeapNode temp = heap_arr[1];
            heap_arr[1] = heap_arr.back();
            heap_arr.pop_back();

            sz--;
            heapify_down(heap_arr.data(), sz, 1);

            Entry *entry = container_of(temp.idx, Entry, idx);
            string _k = entry->key;

            LookupKey key = {{NULL, str_hash((uint8_t *)_k.data(), _k.length())}, _k};
            hm_delete(&(g_data.db), &(key.node), &eq);
            del_entry(entry);

            continue;
        }
        break;
    }
}

bool extract_uint64(Buffer *out, string s, uint64_t *ptr)
{
    if (s[0] == '-')
    {

        out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "Non negative int expected !! \n");
        return false;
    }

    for (char c : s)
    {
        if (c < '0' || c > '9')
        {

            out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "(int) expected !! \n");
            return false;
        }
    }

    try
    {
        *ptr = static_cast<uint64_t>(stoull(s));
    }
    catch (const std::out_of_range &e)
    {
        out_err(out, static_cast<uint8_t>(ERR_TOO_BIG), "out of range !! \n");
        return false;
    }

    return true;
}

bool extract_uint32(Buffer *out, string s, uint32_t *ptr)
{
    if (s[0] == '-')
    {

        out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "Non negative int expected !! \n");
        return false;
    }

    for (char c : s)
    {
        if (c < '0' || c > '9')
        {

            out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "(int) expected !! \n");
            return false;
        }
    }

    try
    {
        *ptr = stoi(s);
    }
    catch (const std::out_of_range &e)
    {
        out_err(out, static_cast<uint8_t>(ERR_TOO_BIG), "out of range !! \n");
        return false;
    }

    return true;
}

bool extract_dbl(Buffer *out, string s, double *ptr)
{
    try
    {
        *ptr = stod(s);
    }
    catch (const std::invalid_argument &e)
    {
        out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "(dbl) expected !! \n");
        return false;
    }
    catch (const std::out_of_range &e)
    {
        out_err(out, static_cast<uint8_t>(ERR_TOO_BIG), "out of range !! \n");
        return false;
    }

    size_t len = s.length();

    int i = 1;
    while (i < len && s[i] != '.')
    {
        if (s[i] < '0' || s[i] > '9')
        {

            out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "(dbl) expected !! \n");
            return false;
        }
        i++;
    }

    if (i == s.length())
        return true;

    i = i + 1;
    while (i < len)
    {
        if (s[i] < '0' || s[i] > '9')
        {

            out_err(out, static_cast<uint8_t>(ERR_WRONG_ARG), "(dbl) expected !! \n");
            return false;
        }
        i++;
    }

    return true;
}

//  Returns 0 for key not exist, 1 for success.
void handle_pexpire(Buffer *out, const vector<string> &cmd)
{

    uint64_t exp_ms;
    extract_uint64(out, cmd[2], &exp_ms);

    string _k = cmd[1];
    LookupKey key = {{NULL, str_hash((uint8_t *)_k.data(), _k.length())}, _k};

    HNode *hnode = hm_lookup(&(g_data.db), &(key.node), &eq);
    if (!hnode)
        return out_int(out, 0);

    Entry *entry = container_of(hnode, Entry, node);

    uint64_t curr_time = static_cast<uint64_t>(get_monotonic_ms());
    uint64_t new_exp_time = curr_time + exp_ms;

    vector<HeapNode> &heap_arr = g_data.heap_arr;
    if (entry->idx != -1)
    {
        if (curr_time > heap_arr[entry->idx].val)
            return out_int(out, 0);

        heap_arr[entry->idx].val = new_exp_time;
        return out_int(out, 1);
    }

    size_t sz = heap_arr.size();
    entry->idx = sz;
    heap_arr.push_back({new_exp_time, &entry->idx});

    sz++;
    heapify_up(heap_arr.data(), sz, sz - 1);
    return out_int(out, 1);
}

// Returns -2 for key not exist, -1 for key exist but no expiration, ms: time-to-live in ms
void handle_pttl(Buffer *out, string _k)
{
    LookupKey key = {{NULL, str_hash((uint8_t *)_k.data(), _k.length())}, _k};

    HNode *hnode = hm_lookup(&(g_data.db), &(key.node), &eq);
    if (!hnode)
        return out_int(out, -2);

    Entry *entry = container_of(hnode, Entry, node);
    if (entry->idx == -1)
        return out_int(out, -1);

    uint64_t curr_time = static_cast<uint64_t>(get_monotonic_ms());
    uint64_t exp_time = g_data.heap_arr[entry->idx].val;
    if (curr_time > exp_time)
        return out_int(out, -2);

    return out_int(out, exp_time - curr_time);
}

void handle_get(Buffer *out, string _k)
{
    LookupKey key = {{NULL, str_hash((uint8_t *)_k.data(), _k.length())}, _k};

    HNode *hnode = hm_lookup(&(g_data.db), &(key.node), &eq);
    if (!hnode)
        return out_nil(out);

    Entry *entry = container_of(hnode, Entry, node);

    if (entry->type != T_STR)
    {
        return out_err(out, ERR_UNKNOWN, "(str) expected !! \n");
    }

    string str = get<string>(entry->val);
    out_str(out, (uint8_t *)str.data(), str.length());
}

void handle_set(Buffer *out, string _k, string _v)
{
    LookupKey key = {{NULL, str_hash((uint8_t *)_k.data(), _k.length())}, _k};

    HNode *hnode = hm_lookup(&(g_data.db), &(key.node), &eq);

    if (hnode)
    {
        Entry *entry = container_of(hnode, Entry, node);
        if (entry->type != T_STR)
        {
            return out_err(out, ERR_UNKNOWN, "(str) expected !! \n");
        }
        entry->val = _v;
    }
    else
    {
        Entry *entry = new Entry();
        entry->node.hcode = str_hash((uint8_t *)_k.data(), _k.length());
        entry->key = _k;
        entry->type = T_STR;
        entry->val = _v;

        hm_insert(&(g_data.db), &(entry->node));
    }

    return out_nil(out);
}

void thread_del_entry()
{
}

void handle_del(Buffer *out, string _k)
{
    LookupKey key = {{NULL, str_hash((uint8_t *)_k.data(), _k.length())}, _k};

    HNode *to_del = hm_delete(&(g_data.db), &(key.node), &eq);
    if (to_del)
    {
        Entry *entry = container_of(to_del, Entry, node);
        if (entry->idx != -1)
        {
            vector<HeapNode> &heap_arr = g_data.heap_arr;
            heap_arr[entry->idx] = heap_arr.back();
            heap_arr.pop_back();
            heapify_down(heap_arr.data(), heap_arr.size(), entry->idx);
        }

        del_entry(entry);
        return out_int(out, 1);
    }

    return out_int(out, 0);
}

// Returns all keys.
void handle_keys(Buffer *out)
{
    size_t sz = hm_size(&(g_data.db));
    out_arr(out, (uint32_t)sz);
    hm_foreach(&(g_data.db), out, &cb_keys);
}

// Returns total no. of keys.
void handle_size(Buffer *out)
{
    size_t sz = hm_size(&(g_data.db));
    out_int(out, (uint64_t)sz);
}

// To add a new entry in sorted set.
void handle_zadd(Buffer *out, const vector<string> &cmd)
{

    double score;
    if (!extract_dbl(out, cmd[2], &score))
        return;

    LookupKey key = {{NULL, str_hash((uint8_t *)cmd[1].data(), cmd[1].length())}, cmd[1]};

    HNode *hnode = hm_lookup(&(g_data.db), &(key.node), &eq);
    if (hnode)
    {
        Entry *entry = container_of(hnode, Entry, node);
        if (entry->type != T_ZSET)
        {
            return out_err(out, static_cast<uint8_t>(ERR_UNKNOWN), "(zset) exptected !! \n");
        }

        ZSet *_addr_ = &(get<ZSet>(entry->val));
        zset_insert(_addr_, (char *)cmd[3].data(), cmd[3].length(), score);
    }
    else
    {

        Entry *entry = new Entry();

        entry->node.hcode = key.node.hcode; // already computed above
        entry->key = cmd[1];
        entry->type = T_ZSET;

        hm_insert(&(g_data.db), &(entry->node)); // pushing in outer most hashtable

        // 1. This explicitly tells the variant to switch to ZSet and initializes it
        // 2. Now you can safely take the address to pass to your function
        ZSet *_addr_ = &(entry->val.emplace<ZSet>());
        zset_insert(_addr_, (char *)cmd[3].data(), cmd[3].length(), score);
    }
    return out_nil(out);
}

static ZSet *get_zset(Buffer *out, string zset_name)
{
    LookupKey key = {{NULL, str_hash((uint8_t *)zset_name.data(), zset_name.length())}, zset_name};

    HNode *hnode = hm_lookup(&(g_data.db), &(key.node), &eq);
    if (!hnode)
    {
        out_nil(out);
        return NULL;
    }

    Entry *entry = container_of(hnode, Entry, node);
    if (entry->type != T_ZSET)
    {
        out_err(out, static_cast<uint8_t>(ERR_UNKNOWN), "(zset) expected !! \n");
        return NULL;
    }

    ZSet *_addr_ = &(get<ZSet>(entry->val));
    return _addr_;
}

// Returns score of tuple in sorted set.
void handle_zscore(Buffer *out, const vector<string> &cmd)
{
    ZSet *zset = get_zset(out, cmd[1]);
    if (!zset)
        return;

    ZNode *node = zset_lookup(zset, (char *)cmd[2].data(), cmd[2].length());
    if (!node)
    {
        return out_nil(out);
    }

    double score = node->score;
    return out_dbl(out, score);
}

// To remove an entry in sorted set.
void handle_zrem(Buffer *out, const vector<string> &cmd)
{
    ZSet *zset = get_zset(out, cmd[1]);
    if (!zset)
        return;

    ZNode *node = zset_lookup(zset, (char *)cmd[2].data(), cmd[2].length());
    if (!node)
    {
        return out_int(out, 0);
    }

    double score = node->score;
    zset_delete(zset, node);

    free(node);
    return out_dbl(out, score);
}

// To find rank of via name in sorted set.
void handle_zrank(Buffer *out, const vector<string> &cmd)
{
    ZSet *zset = get_zset(out, cmd[1]);
    if (!zset)
        return;

    ZNode *znode = zset_lookup(zset, (char *)cmd[2].data(), cmd[2].length());
    if (!znode)
        return out_nil(out);

    int64_t rank = avl_rank(&znode->avl_node);
    return out_int(out, rank);
}

// To find total no. of tuples having score lying in a specific range in sorted set.
void handle_zcount(Buffer *out, const vector<string> &cmd)
{
    ZSet *zset = get_zset(out, cmd[1]);
    if (!zset)
        return;

    double min_v, max_v;
    if (!extract_dbl(out, cmd[2], &min_v))
        return;
    if (!extract_dbl(out, cmd[3], &max_v))
        return;

    int64_t count = zset_count(zset, min_v, max_v);
    return out_int(out, count);
}

// To find tuples which are at an offset from the first entry >= (score, name) in sorted set.
void handle_zquery(Buffer *out, const vector<string> &cmd) // zquery zset score name offset limit
{
    ZSet *zset = get_zset(out, cmd[1]);
    if (!zset)
        return;

    double score;
    if (!extract_dbl(out, cmd[2], &score))
        return;

    ZNode *z_node = ceil_or_equal(zset, score, (char *)cmd[3].data(), cmd[3].length());

    if (!z_node)
        return out_arr(out, 0);

    uint32_t offset, limit;

    if (!extract_uint32(out, cmd[4], &offset))
        return;

    if (!extract_uint32(out, cmd[5], &limit))
        return;

    ZNode *curr_node = zset_offset(z_node, offset);

    uint8_t tag = static_cast<uint8_t>(TAG_ARR);
    buf_append(out, &tag, 1);

    size_t addr_offset = out->size();

    size_t sz = 0;
    buf_append(out, (uint8_t *)&sz, 4); // dummy arr length

    while (curr_node && limit > 0)
    {
        out_str(out, (uint8_t *)&curr_node->str, curr_node->sz);
        out_dbl(out, curr_node->score);
        curr_node = zset_offset(curr_node, 1);
        limit--;

        sz += 2;
    }

    memcpy(out->arr.data() + addr_offset, (uint32_t *)&sz, 4);
}

// To find total entries in sorted_set.
void handle_zcard(Buffer *out, const vector<string> &cmd)
{
    ZSet *zset = get_zset(out, cmd[1]);
    return zset ? out_int(out, zset->root->cnt) : out_int(out, 0);
}

void req_st(Buffer *out)
{
    size_t dummy_sz = 0;
    buf_append(out, (uint8_t *)&dummy_sz, 4);
}

void req_en(Buffer *out)
{
    size_t final_sz = out->size() - 4; // 4 bytes for size
    uint8_t *_pos_ = out->arr.data() + out->data_begin;

    // if (final_sz > k_max_msg)
    // {
    //     fprintf(stderr, "response too long \n");
    //     out->data_end = out->data_begin + 4;
    //     return out_err(out, static_cast<uint8_t>(ERR_TOO_BIG), "invalid command !! \n");
    // }
    memcpy(_pos_, (uint32_t *)&final_sz, 4);
}

static void handle_req(Buffer *out, const vector<string> &cmd)
{
    if (cmd.empty())
    {
        return out_err(out, static_cast<uint8_t>(ERR_UNKNOWN), "invalid command !! \n");
    }
    if (cmd[0] == "pexpire" && cmd.size() == 3) // PEXPIRE KEY MILLISECONDS
    {
        return handle_pexpire(out, cmd);
    }
    if (cmd[0] == "pttl" && cmd.size() == 2) // PTTL KEY
    {
        return handle_pttl(out, cmd[1]);
    }
    if (cmd[0] == "get" && cmd.size() == 2) // GET KEY
    {
        return handle_get(out, cmd[1]);
    }
    if (cmd[0] == "set" && cmd.size() == 3) // SET KEY VALUE
    {
        return handle_set(out, cmd[1], cmd[2]);
    }
    if (cmd[0] == "del" && cmd.size() == 2) // DEL KEY
    {
        return handle_del(out, cmd[1]);
    }
    if (cmd[0] == "keys" && cmd.size() == 1) // KEYS
    {
        return handle_keys(out);
    }
    if (cmd[0] == "size" && cmd.size() == 1) // SIZE
    {
        return handle_size(out);
    }
    if (cmd[0] == "zadd" && cmd.size() == 4) // ZADD KEY SCORE NAME
    {
        return handle_zadd(out, cmd);
    }
    if (cmd[0] == "zscore" && cmd.size() == 3) // ZSCORE KEY NAME
    {
        return handle_zscore(out, cmd);
    }
    if (cmd[0] == "zrem" && cmd.size() == 3) // ZREM KEY NAME
    {
        return handle_zrem(out, cmd);
    }
    if (cmd[0] == "zrank" && cmd.size() == 3) // ZRANK KEY NAME
    {
        return handle_zrank(out, cmd);
    }
    if (cmd[0] == "zcount" && cmd.size() == 4) // ZCOUNT KEY MIN MAX
    {
        return handle_zcount(out, cmd);
    }
    if (cmd[0] == "zquery" && cmd.size() == 6) // ZQUERY KEY SCORE NAME OFFSET LIMIT
    {
        return handle_zquery(out, cmd);
    }
    if (cmd[0] == "zcard" && cmd.size() == 2) // ZCARD KEY
    {
        return handle_zcard(out, cmd);
    }

    return out_err(out, static_cast<uint8_t>(ERR_UNKNOWN), "invalid command !! \n");
}

static bool try_one_request(Conn *conn)
{
    Buffer *in_buffer = conn->incoming_buffer;
    if (in_buffer->size() < 4)
        return false;

    uint8_t *curr = in_buffer->arr.data() + in_buffer->data_begin;

    uint32_t len; // total length of req
    memcpy(&len, curr, 4);

    if (len > k_max_msg)
    {
        fprintf(stderr, "msg too long !! \n");
        conn->want_close = true;
        return false;
    }

    curr += 4;

    if (in_buffer->size() < 4 + len)
        return false;

    vector<string> cmd;
    parse_req(conn, cmd);

    Buffer *out_buffer = conn->outgoing_buffer;
    // if (cmd.size() == 0)
    // {
    //     out_err(out_buffer, ERR_UNKNOWN, "invalid command !!");
    //     conn->want_close = true;
    //     return false;
    // }

    req_st(out_buffer); // saving first 4 bytes to store overall size
    handle_req(out_buffer, cmd);
    req_en(out_buffer); // will paste the overall size to output buffer

    buf_consume(in_buffer, 4 + size_t(len));

    return true;
}

static void handle_write(Conn *conn)
{
    Buffer *buffer = conn->outgoing_buffer;

    assert(!buffer->empty());
    ssize_t rv = write(conn->fd, buffer->arr.data() + buffer->data_begin, buffer->size());
    if (rv == -1)
    {
        if (errno != EAGAIN)
        { // write buffer is not full still error
            conn->want_close = true;
            msg_err("write() error");
        }
        return;
    }

    buf_consume(buffer, (size_t)rv);

    if (buffer->empty())
    {
        conn->want_write = false;
        conn->want_read = true;
    }
}

static void handle_read(Conn *conn)
{
    uint8_t buf[64 * 1024];
    ssize_t rv = read(conn->fd, buf, sizeof(buf));

    if (rv == -1)
    {
        if (errno != EAGAIN)
        { // read buffer is not empty still error
            conn->want_close = true;
            msg_err("read() error");
        }
        return;
    }

    Buffer *buffer = conn->incoming_buffer;
    if (rv == 0)
    {
        if (buffer->empty())
        {
            fprintf(stderr, "client closed \n");
        }
        else
        {
            fprintf(stderr, "unexpected EOF");
        }
        conn->want_close = true;
        return; // want close
    }

    buf_append(buffer, buf, (size_t)rv);
    while (try_one_request(conn))
    {
    };

    if (!conn->outgoing_buffer->empty())
    {
        conn->want_write = true;
        conn->want_read = false;
        return handle_write(conn);
    }
}

int main()
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)); // to tell it is fine to use the previous instance of closed immediately

    struct sockaddr_in addr = {};

    addr.sin_addr.s_addr = htonl(0); // wildcard ip address ie. will be for all my ip like private, public etc.
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT_NO);

    int res_b = bind(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (res_b)
    {
        die("bind()");
    }

    int res_l = listen(fd, SOMAXCONN); // 4096 in linux
    if (res_l)
    {
        die("listen()");
    }

    DLL_init(&g_data.head);
    thread_pool_init(&g_data.tp, 4); // creating 4 threads in thread pool

    vector<pollfd> poll_args; // arg to poll()

    int cnt = 0;
    while (1)
    {
        poll_args.clear();

        poll_args.push_back({fd, POLLIN, 0}); // new connection treated as "read"
        for (Conn *conn : g_data.fd2conn)
        {
            if (!conn)
                continue;
            pollfd poll_arg = {conn->fd, POLLERR, 0}; // extra caution to look for POLL_ERR
            if (conn->want_read)
            {
                poll_arg.events |= POLLIN;
            }
            if (conn->want_close)
            {
                poll_arg.events |= POLLOUT;
            }
            poll_args.push_back(poll_arg);
        }

        int rv = poll(poll_args.data(), nfds_t(poll_args.size()), get_next_ms()); // data() converts into c-style address
        if (rv < 0 && errno == EINTR)
        { // background system interrupt while poll sleeps
            continue;
        }
        if (rv < 0)
        {
            die("poll()");
        }

        if (poll_args[0].revents)
        {
            if (Conn *conn = handle_accept(fd))
            {
                if (g_data.fd2conn.size() <= (size_t)conn->fd)
                {
                    g_data.fd2conn.resize(conn->fd + 1);
                }
                assert(!g_data.fd2conn[conn->fd]);
                g_data.fd2conn[conn->fd] = conn;
            }
        }

        for (int i = 1; i < poll_args.size(); i++)
        {
            pollfd pfd = poll_args[i];
            Conn *conn = g_data.fd2conn[pfd.fd];

            bool is_ready = ((pfd.revents && POLLIN) || (pfd.revents & POLLOUT));
            if (is_ready)
            {
                conn->last_req_ms = get_monotonic_ms();

                DLL_detatch(&conn->node);
                DLL_insert_en(&g_data.head, &conn->node);

                if (pfd.revents & POLLIN)
                {
                    handle_read(g_data.fd2conn[pfd.fd]);
                }
                if (pfd.revents & POLLOUT)
                {
                    handle_write(g_data.fd2conn[pfd.fd]);
                }
            }

            if ((pfd.revents & POLLERR) || conn->want_close) // POLLERR -> HARDWARE/ PROTOCOL error
            {
                destroy_conn(conn);
            }
        }

        // remove idle connections
        remove_idle();

        // remove expired entries
        remove_exp_entries();
    }
    return 0;
}