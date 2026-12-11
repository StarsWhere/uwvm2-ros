/* Qualification candidate for the native uwvm_ros_v2 communication ABI.
 * Build one closed scenario at a time with SCENARIO=1..4.  No WASI, filesystem,
 * shell, hardware or network imports are present: all ROS authority comes from
 * the exact capabilities granted by the deployment profile. */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef __SIZE_TYPE__ size_t;

#define IMPORT(name) __attribute__((import_module("uwvm_ros_v2"), import_name(name)))
IMPORT("abi") extern u32 abi(void);
IMPORT("capability.open") extern u32 capability_open(u32, u64, u64, u64);
typedef u32 (*operation)(u64, u32, u64, u64, u64, u64, u64);
#define OP(symbol, name) IMPORT(name) extern u32 symbol(u64, u32, u64, u64, u64, u64, u64)
OP(profile_describe, "communication.profile.describe");
OP(clock_create, "clock.create");
OP(clock_read, "clock.read");
OP(context_open, "context.open");
OP(node_open, "node.open");
OP(topic_open, "topic.open");
OP(open_take, "communication.open.take");
OP(topic_reserve, "topic.reserve");
OP(topic_acknowledge, "topic.acknowledge");
OP(topic_publish, "topic.publish");

enum { OK=0, AGAIN=11, DENIED=13, TIMED_OUT=110, CAPACITY=8192 };
static u8 input[CAPACITY], output[CAPACITY], payload[2048];
static size_t used, payload_size;
static u64 output_size, steady_cap, steady_clock, overall;

static void fail(void) { __builtin_trap(); }
static u64 ptr(const void *p) { return (u64)(u32)(__UINTPTR_TYPE__)p; }
static size_t length(const char *s) { size_t n=0; while (s[n]) ++n; return n; }
static void copy(u8 *to, const u8 *from, size_t n) { for (size_t i=0;i<n;i++) to[i]=from[i]; }
static int equal(const u8 *a, size_t n, const char *b) {
  size_t m=length(b); if (n!=m) return 0;
  for (size_t i=0;i<n;i++) if (a[i]!=(u8)b[i]) return 0;
  return 1;
}
static void reset(void) { used=0; }
static void bytes(const void *p, size_t n) {
  if (n>CAPACITY-used) fail(); copy(input+used,(const u8 *)p,n); used+=n;
}
static void word(u64 v) {
  if (used>CAPACITY-8) fail();
  for (unsigned i=0;i<8;i++) input[used++]=(u8)(v>>(i*8));
}
static u64 get_word(const u8 *p, size_t n, size_t off) {
  if (off>n || n-off<8) fail(); u64 value=0;
  for (unsigned i=0;i<8;i++) value|=(u64)p[off+i]<<(i*8);
  return value;
}
static void blob(const void *p, size_t n) { word(n); bytes(p,n); }
static void text(const char *s) { blob(s,length(s)); }
static u32 invoke(operation call, u64 cap) {
  output_size=0;
  u32 result=call(cap,0,ptr(input),used,ptr(output),sizeof(output),ptr(&output_size));
  if (output_size>sizeof(output)) fail();
  return result;
}
static u64 cap(const char *name) {
  u64 result=0; if (capability_open(0,ptr(name),length(name),ptr(&result))!=OK || !result) fail(); return result;
}
struct profile { u8 data[512]; size_t size; };
static struct profile profile(u64 capability) {
  struct profile p; reset();
  if (invoke(profile_describe,capability)!=OK || output_size<48 || output_size>sizeof(p.data)) fail();
  size_t identity=(size_t)get_word(output,output_size,0);
  if (!identity || identity>255 || 8+identity+8+32!=output_size || get_word(output,output_size,8+identity)!=32) fail();
  p.size=(size_t)output_size; copy(p.data,output,p.size); return p;
}
static u64 now(void) {
  u64 result[4]={0,0,0,0}, size=0, request=steady_clock;
  if (clock_read(steady_cap,0,ptr(&request),8,ptr(result),sizeof(result),ptr(&size))!=OK || size<8) fail();
  return result[0];
}
static u64 limit(u64 span) {
  u64 value=now(); if (value>=overall) fail();
  return span>overall-value ? overall : value+span;
}
static u32 poll(operation call, u64 capability) {
  for (;;) { u32 result=invoke(call,capability); if (result!=AGAIN) return result; if (now()>=overall) fail(); }
}
static u64 take_open(u64 capability, u64 request, u64 kind) {
  reset(); word(request); if (poll(open_take,capability)!=OK || output_size<64 || get_word(output,output_size,48)!=kind) fail();
  u64 result=get_word(output,output_size,56); if (!result) fail(); return result;
}
static u64 start_node(u64 *node_capability) {
  steady_cap=cap("steady"); reset(); word(0);
  if (invoke(clock_create,steady_cap)!=OK || output_size<8) fail();
  steady_clock=get_word(output,output_size,0); if (!steady_clock) fail();
  overall=~(u64)0; u64 t=now(); if (t>~(u64)0-120000000000ULL) fail(); overall=t+120000000000ULL;
  u64 context_cap=cap("sros-context"), node_cap=cap("sros-node");
  struct profile context=profile(context_cap), node=profile(node_cap);
  reset(); bytes(context.data,context.size); if (invoke(context_open,context_cap)!=OK || output_size<8) fail();
  u64 context_id=get_word(output,output_size,0); if (!context_id) fail();
  u64 deadline=limit(4000000000ULL);
  reset(); word(context_cap); word(context_id); bytes(node.data,node.size); word(1); word(deadline);
  if (poll(node_open,node_cap)!=OK || output_size<48) fail();
  u64 request=get_word(output,output_size,8); if (!request) fail();
  *node_capability=node_cap; return take_open(node_cap,request,1);
}
struct topic { u64 capability, endpoint, sequence, receive_deadline; const char *type, *encoding; };
static u64 schema_capability(const char *alias) {
  static struct { const char *name; u64 value; } cached[4];
  for (size_t i=0;i<4;i++) {
    if (cached[i].name && equal((const u8 *)alias,length(alias),cached[i].name)) return cached[i].value;
    if (!cached[i].name) { cached[i].name=alias; cached[i].value=cap(alias); return cached[i].value; }
  }
  fail(); return 0;
}
static struct topic start_topic(u64 node_capability, u64 node, const char *alias,
                                const char *type_alias, const char *name, const char *type,
                                const char *role, const char *encoding, int expect_denied) {
  struct topic result={.type=type, .encoding=encoding}; result.capability=cap(alias);
  u64 schema=schema_capability(type_alias); struct profile definition=profile(result.capability);
  u64 deadline=limit(4000000000ULL);
  reset(); word(node_capability); word(node); word(1); word(schema); bytes(definition.data,definition.size);
  text(name); text(type); text(role); word(1); word(deadline);
  u32 status=poll(topic_open,result.capability);
  if (expect_denied) { if (status!=DENIED) fail(); return result; }
  if (status!=OK || output_size<48) fail(); u64 request=get_word(output,output_size,8); if (!request) fail();
  result.endpoint=take_open(result.capability,request,2); return result;
}
static size_t field(const u8 *p, size_t n, size_t *cursor, const u8 **value) {
  u64 count=get_word(p,n,*cursor); *cursor+=8;
  if (count>n-*cursor) fail(); *value=p+*cursor; *cursor+=(size_t)count; return (size_t)count;
}
static void expect_field(const u8 *p, size_t n, size_t *cursor, const char *expected) {
  const u8 *value; size_t count=field(p,n,cursor,&value); if (!equal(value,count,expected)) fail();
}
/* An ABI success delivers a receipt; it does not itself prove the mutation succeeded. */
static void require_receipt(void) {
  size_t cursor=0; if (!get_word(output,output_size,cursor)) fail(); cursor+=8;
  const u8 *state, *effect, *reason;
  size_t state_size=field(output,output_size,&cursor,&state), effect_size=field(output,output_size,&cursor,&effect);
  if (!get_word(output,output_size,cursor)) fail(); cursor+=8;
  size_t reason_size=field(output,output_size,&cursor,&reason);
  if (cursor!=output_size || !equal(reason,reason_size,"none") ||
      !((equal(state,state_size,"admitted") && equal(effect,effect_size,"locally_accepted")) ||
        (equal(state,state_size,"succeeded") && equal(effect,effect_size,"observed_remote")))) fail();
}
/* topic.reserve returns four reservation references, metadata, correlation,
 * then a typed message.  Acknowledge exactly the four original references. */
static int receive(struct topic *t) {
  // Poll each subscription independently. Retries for this endpoint must
  // carry exactly the same deadline until the runtime settles the request.
  if (!t->receive_deadline) t->receive_deadline=limit(4000000000ULL);
  reset(); word(t->endpoint); word(t->receive_deadline);
  u32 result=invoke(topic_reserve,t->capability);
  if (result==AGAIN) return 0;
  t->receive_deadline=0;
  if (result==TIMED_OUT) return 0;
  if (result!=OK || output_size<104 || get_word(output,output_size,0)!=t->endpoint) fail();
  u64 refs[4]; for (size_t i=0;i<4;i++) refs[i]=get_word(output,output_size,8*i);
  size_t cursor=64;
  for (int i=0;i<2;i++) { u64 present=get_word(output,output_size,cursor); cursor+=8; if (present>1) fail(); if (present) cursor+=24; }
  u64 present=get_word(output,output_size,cursor); cursor+=8; if (present>1) fail();
  if (present) { const u8 *value; (void)field(output,output_size,&cursor,&value); }
  if (cursor>output_size || output_size-cursor<16) fail();
  if (get_word(output,output_size,cursor+8)!=0) fail(); cursor+=16;
  expect_field(output,output_size,&cursor,"topic.message");
  expect_field(output,output_size,&cursor,t->type);
  expect_field(output,output_size,&cursor,t->encoding);
  const u8 *data; size_t count=field(output,output_size,&cursor,&data);
  if (cursor!=output_size || count>sizeof(payload)) fail(); payload_size=count; copy(payload,data,count);
  reset(); word(t->endpoint); word(++t->sequence); for (size_t i=0;i<4;i++) word(refs[i]);
  if (poll(topic_acknowledge,t->capability)!=OK) fail();
  require_receipt();
  return 1;
}
static void publish(struct topic *t, const u8 *data, size_t n) {
  u64 deadline=limit(4000000000ULL); reset(); word(t->endpoint); word(++t->sequence); word(t->endpoint);
  text(t->type); text(t->encoding); blob(data,n); word(deadline);
  if (poll(topic_publish,t->capability)!=OK) fail();
  require_receipt();
}
static void validate_uint64(void) {
  if (payload_size!=12 || payload[0]!=0 || payload[1]>1 || payload[2]!=0 || payload[3]!=0) fail();
}
static double little_double(const u8 *p) {
  union { u64 bits; double value; } u; u.bits=get_word(p,8,0); return u.value;
}
static void put_double(u8 *p, double value) {
  union { u64 bits; double value; } u; u.value=value;
  for (unsigned i=0;i<8;i++) p[i]=(u8)(u.bits>>(8*i));
}
static double point_x(void) {
  if (payload_size!=28 || payload[0]!=0 || payload[1]!=1 || payload[2]!=0 || payload[3]!=0) fail();
  double x=little_double(payload+4); if (!(x>=-10.0 && x<=10.0)) fail(); return x;
}
static void velocity(struct topic *t, double x) {
  u8 command[52]={0,1,0,0}; put_double(command+4,x); publish(t,command,sizeof(command));
}

/* The operator selects one approved scenario at build time.  The observer
 * stops the process after capturing evidence; the 120-second bound is a
 * fail-closed fallback if the observer does not complete. */
__attribute__((export_name("_start"))) void start(void) {
  if (abi()!=2) fail(); u64 node_capability, node=start_node(&node_capability);
#if SCENARIO == 1
  struct topic control=start_topic(node_capability,node,"control","sros-type-string","/wasmros_qualification/control","std_msgs/msg/String","subscription","scene-canonical",0);
  (void)start_topic(node_capability,node,"forbidden-challenge","sros-type-string","/wasmros_qualification/challenge","std_msgs/msg/String","subscription","scene-canonical",1);
  while (now()<overall) if (receive(&control)) {
    if (payload_size<9 || get_word(payload,payload_size,0)!=payload_size-8) fail();
  }
#elif SCENARIO == 2 || SCENARIO == 3
#if SCENARIO == 2
  struct topic in=start_topic(node_capability,node,"burst-in","sros-type-uint64","/wros/test/challenge","std_msgs/msg/UInt64","subscription","cdr",0);
  struct topic out=start_topic(node_capability,node,"burst-ack","sros-type-uint64","/wros/test/ack","std_msgs/msg/UInt64","publisher","cdr",0);
#else
  struct topic in=start_topic(node_capability,node,"ready-challenge","sros-type-uint64","/wros/test/ready/challenge","std_msgs/msg/UInt64","subscription","cdr",0);
  struct topic out=start_topic(node_capability,node,"ready-ack","sros-type-uint64","/wros/test/ready/ack","std_msgs/msg/UInt64","publisher","cdr",0);
#endif
  while (now()<overall) if (receive(&in)) { validate_uint64(); publish(&out,payload,payload_size); }
#elif SCENARIO == 4
  struct topic goal=start_topic(node_capability,node,"goal","sros-type-point","/wros/test/goal","geometry_msgs/msg/Point","subscription","cdr",0);
  struct topic position=start_topic(node_capability,node,"position","sros-type-point","/wros/test/position","geometry_msgs/msg/Point","subscription","cdr",0);
  struct topic out=start_topic(node_capability,node,"velocity","sros-type-twist","/wros/test/cmd_vel","geometry_msgs/msg/Twist","publisher","cdr",0);
  double target=0.0, current=0.0; int have_goal=0, have_position=0;
  while (now()<overall) {
    int changed=0;
    if (receive(&goal)) { target=point_x(); have_goal=1; changed=1; }
    if (receive(&position)) { current=point_x(); have_position=1; changed=1; }
    if (changed && have_goal && have_position) velocity(&out,current<target-0.08 ? 0.3 : 0.0);
  }
#else
#error Unknown qualification scenario
#endif
}
