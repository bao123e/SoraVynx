/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "backend.h"
#include "vendor/minhook/include/MinHook.h"
#include <string.h>
#include <limits.h>
#include <stdio.h>
volatile LONG feature_flags[FEATURE_COUNT],capabilities[FEATURE_COUNT];
volatile LONG multi_count=2,vacuum_distance=3,aura_radius=3;
static enum StartupCode backend_error=SV_STARTING;
static int hook_status;
enum StartupCode backend_startup_error(void){return backend_error;}
int backend_hook_status(void){return hook_status;}
LONG read_atomic(volatile LONG *value){return InterlockedCompareExchange(value,0,0);}
static bool on(enum Feature f){return read_atomic(&capabilities[f])&&read_atomic(&feature_flags[f]);}

enum ABI { A_HIT, A_VOID, A_INTBOOL, A_INT, A_VALUE8, A_TOUGHNESS, A_DAMAGE };
enum TargetID { HIT_ACTOR,HIT_AREA,HIT_COMPONENT,HIT_WEAPON,HIT_BULLET,REDUCE,RESET,CLEAR,SET_ENERGY,DRIVE,TOUGHNESS,REAL_DAMAGE,UPDATE_CD,TARGET_COUNT };
struct Target {const char *type,*name,*ret;int count,abi;const char *params[9];const void *method;int group;volatile LONG observed;};
static struct Target targets[TARGET_COUNT]={
#define HIT_PARAMS {"HitBox","System.Int32","System.Int32","LogicEntity","DeterministicRaycastHit&","System.Boolean&","UnityEngine.GameObject","System.Boolean","System.Boolean"}
 {"AdventureActor","OnHitActor","System.Boolean",9,A_HIT,HIT_PARAMS,0,-1,0},
 {"AreaEffectEntity","OnHitActor","System.Boolean",9,A_HIT,HIT_PARAMS,0,-1,0},
 {"AreaEffect_AttackComponent","OnHitActor","System.Boolean",9,A_HIT,HIT_PARAMS,0,-1,0},
 {"AdventureWeapon","OnHitActor","System.Boolean",9,A_HIT,HIT_PARAMS,0,-1,0},
 {"AdventureBulletBase","OnHitActor","System.Boolean",9,A_HIT,HIT_PARAMS,0,-1,0},
#undef HIT_PARAMS
 {"PlayerSkillCd","ReduceSkillSection","System.Void",2,A_INTBOOL,{"System.Int32","System.Boolean"},0,-1,0},
 {"PlayerSkillCd","ResetUseInterval","System.Void",1,A_INT,{"System.Int32"},0,-1,0},
 {"PlayerSkillCd","ClearEnergy","System.Void",0,A_VOID,{0},0,-1,0},
 {"SkillInfo","set_currentEnergy","System.Void",1,A_VALUE8,{"TrueSync.FDP"},0,-1,0},
 {"AdventureModuleController","DriveUpdate","System.Void",0,A_VOID,{0},0,-1,0},
 {"MonsterToughnessInfo","DamageToToughness","System.Boolean",3,A_TOUGHNESS,{"AdventureActor","System.Int64","System.Collections.Generic.IList<System.Int32>"},0,-1,0},
 {"AdventureActor","RealDamage","System.Void",3,A_DAMAGE,{"System.Int64","System.Boolean","Nova.Client.Recorder.Types.Damage"},0,-1,0},
 {"PlayerSkillCd","UpdateSkillCD","System.Void",1,A_VALUE8,{"TrueSync.FP"},0,-1,0}
};
#define MAX_GROUPS 16
struct Group {void *entry,*original;int abi;bool conflict,enabled;volatile LONG entry_calls,null_methods;void *volatile sample_method;};
static struct Group groups[MAX_GROUPS];static int group_count;
static const void *total_energy,*toughness_value,*weapon_attack_id,*reset_all_cd;
static bool frame_vacuum_ready,frame_aura_ready;
static volatile LONG frame_actions[FEATURE_COUNT];
static void *from_weapon_field;
static _Thread_local int hit_depth;

static void record_entry(int slot,const void *method) {
 InterlockedIncrement(&groups[slot].entry_calls);
 if(!method)InterlockedIncrement(&groups[slot].null_methods);
 else InterlockedCompareExchangePointer(&groups[slot].sample_method,(void*)method,NULL);
}

static bool matches(enum TargetID id,int slot,const void *method) {
 if(method&&targets[id].method==method&&targets[id].group==slot) {
  InterlockedIncrement(&targets[id].observed);return true;
 }
 return false;
}
static bool ready(enum TargetID id) {
 int n=targets[id].group;return targets[id].method&&n>=0&&groups[n].enabled;
}
static bool read_box(void *box,void *out,size_t n) {
 if(!box)return false;
 uint32_t align=0;int32_t size=api.class_value_size(api.object_get_class(box),&align);
 if(size!=(int32_t)n)return false;
 void *p=api.object_unbox(box);if(!p)return false;memcpy(out,p,n);return true;
}
static const void *method0(void *klass,const char *name,const char *ret) {
 return find_method(klass,name,ret,0,NULL,false);
}
static const void *method1(void *klass,const char *name,const char *ret,const char *p) {
 const char *params[]={p};return find_method(klass,name,ret,1,params,false);
}

/* All vector/value arguments below are boxed/unboxed by the runtime. No legacy
 * object layouts or fixed-point shifts are used. Executed on DriveUpdate's thread. */
struct Vacuum {
 void *controller_class,*health_field,*alive_field;
 const void *instance,*active_player,*monsters,*transform,*position,*forward,*set_position;
 const void *position_y,*set_y,*sync,*terrain,*scalar,*multiply,*addition;
};
static struct Vacuum vacuum;
static bool setup_vacuum(void) {
 void *module=find_class("","AdventureModuleController");
 vacuum.controller_class=find_class("","AdventurePlayerController");
 vacuum.instance=find_method(vacuum.controller_class,"get_Instance",NULL,0,NULL,true);
 vacuum.active_player=method0(vacuum.controller_class,"get_activedPlayerActor","LogicEntity");
 vacuum.monsters=method0(module,"get_monsterActors","System.Collections.Generic.List<LogicEntity>");
 vacuum.transform=method0(find_class("","LogicEntity"),"get_tsTransform","TrueSyncTransform");
 void *transform=find_class("","TrueSyncTransform");
 vacuum.position=method0(transform,"get_Position","TrueSync.TSVector2");
 vacuum.forward=method0(transform,"get_Forward","TrueSync.TSVector2");
 vacuum.set_position=method1(transform,"set_Position","System.Void","TrueSync.TSVector2");
 vacuum.position_y=method0(transform,"get_PositionY","TrueSync.FP");
 vacuum.set_y=method1(transform,"set_PositionY","System.Void","TrueSync.FP");
 vacuum.sync=method1(find_class("","AdventureActor"),"SyncMovementLocation","System.Void","System.Boolean");
 const char *vp[]={"TrueSync.TSVector2","TrueSync.FP"};
 vacuum.terrain=find_method(find_class("","CommonHelper"),"GetTerrainHeight","TrueSync.FP",2,vp,true);
 void *vector=find_class("TrueSync","TSVector2"),*fp=find_class("TrueSync","FP");
 vacuum.multiply=find_method(vector,"op_Multiply","TrueSync.TSVector2",2,vp,true);
 const char *vv[]={"TrueSync.TSVector2","TrueSync.TSVector2"};
 vacuum.addition=find_method(vector,"op_Addition","TrueSync.TSVector2",2,vv,true);
 const char *integer[]={"System.Int32"};
 vacuum.scalar=find_method(fp,"op_Implicit","TrueSync.FP",1,integer,true);
 vacuum.health_field=find_field(find_class("","AdventureActor"),"actorHealthInfo","ActorHealthInfo",false);
 vacuum.alive_field=find_field(find_class("","ActorHealthInfo"),"_isAlive","System.Boolean",false);
 return vacuum.controller_class&&vacuum.instance&&vacuum.active_player&&vacuum.monsters&&vacuum.transform&&
  vacuum.position&&vacuum.forward&&vacuum.set_position&&vacuum.position_y&&vacuum.set_y&&vacuum.sync&&
  vacuum.terrain&&vacuum.multiply&&vacuum.addition&&vacuum.scalar&&vacuum.health_field&&vacuum.alive_field;
}
static void *active_player(void) {
 bool ok;void *controller=invoke(vacuum.instance,NULL,NULL,&ok);
 if(!ok||!controller||!api.class_is_assignable_from(vacuum.controller_class,api.object_get_class(controller)))return NULL;
 void *player=invoke(vacuum.active_player,controller,NULL,&ok);
 return ok&&is_player(player)?player:NULL;
}
static bool actor_alive(void *actor) {
 void *health=NULL;
 bool alive=false;
 api.field_get_value(actor,vacuum.health_field,&health);
 if(health)api.field_get_value(health,vacuum.alive_field,&alive);
 return alive;
}
enum { MAX_MONSTERS=512 };
struct MonsterList {
 void *list;
 const void *get_count,*get_item;
 int32_t count;
};
static bool monster_count(struct MonsterList *monsters) {
 bool ok;
 void *boxed=invoke(monsters->get_count,monsters->list,NULL,&ok);
 return ok&&read_box(boxed,&monsters->count,sizeof(monsters->count))&&
        monsters->count>=0&&monsters->count<=MAX_MONSTERS;
}
static bool get_monsters(void *module,struct MonsterList *monsters) {
 bool ok;
 monsters->list=invoke(vacuum.monsters,module,NULL,&ok);
 if(!ok||!monsters->list)return false;
 void *klass=api.object_get_class(monsters->list);
 monsters->get_count=method0(klass,"get_Count","System.Int32");
 monsters->get_item=method1(klass,"get_Item","LogicEntity","System.Int32");
 return monsters->get_count&&monsters->get_item&&monster_count(monsters);
}
static void vacuum_update(void *module) {
 static ULONGLONG last;ULONGLONG now=GetTickCount64();if(now-last<100)return;last=now;
 bool ok;void *player=active_player();if(!player)return;
 void *player_transform=invoke(vacuum.transform,player,NULL,&ok);if(!ok||!player_transform)return;
 void *position=invoke(vacuum.position,player_transform,NULL,&ok);if(!ok||!position)return;
 void *forward=invoke(vacuum.forward,player_transform,NULL,&ok);if(!ok||!forward)return;
 int32_t distance=(int32_t)read_atomic(&vacuum_distance);if(distance<1||distance>10)return;
 void *distance_args[]={&distance};void *scale=invoke(vacuum.scalar,NULL,distance_args,&ok);if(!ok||!scale)return;
 void *mul_args[]={api.object_unbox(forward),api.object_unbox(scale)};
 void *scaled=invoke(vacuum.multiply,NULL,mul_args,&ok);if(!ok||!scaled)return;
 void *add_args[]={api.object_unbox(position),api.object_unbox(scaled)};
 void *target=invoke(vacuum.addition,NULL,add_args,&ok);if(!ok||!target)return;
 struct MonsterList monsters;
 if(!get_monsters(module,&monsters))return;
 for(int32_t i=0;i<monsters.count;i++) {
  void *args[]={&i};void *monster=invoke(monsters.get_item,monsters.list,args,&ok);
  if(!ok||!is_monster(monster)||!actor_alive(monster))continue;
  void *tr=invoke(vacuum.transform,monster,NULL,&ok);if(!ok||!tr)continue;
  void *old_y=invoke(vacuum.position_y,tr,NULL,&ok);if(!ok||!old_y)continue;
  void *height_args[]={api.object_unbox(target),api.object_unbox(old_y)};
  void *height=invoke(vacuum.terrain,NULL,height_args,&ok);if(!ok||!height)continue;
  void *pos_args[]={api.object_unbox(target)};invoke(vacuum.set_position,tr,pos_args,&ok);if(!ok)continue;
  void *y_args[]={api.object_unbox(height)};invoke(vacuum.set_y,tr,y_args,&ok);if(!ok)continue;
  bool clear=true;void *sync_args[]={&clear};invoke(vacuum.sync,monster,sync_args,&ok);
  if(ok)InterlockedIncrement(&frame_actions[MOB_VACUUM]);
 }
}

static struct {
 const void *distance,*within,*kill;
} aura;
static ULONGLONG aura_last_tick;

static bool setup_aura(void) {
 const char *vectors[]={"TrueSync.TSVector2","TrueSync.TSVector2"};
 const char *scalars[]={"TrueSync.FP","TrueSync.FP"};
 const char *kill_args[]={"LogicEntity","UnityEngine.GameObject","HitBox.FeatureFlag","HitBox.HitBoxFeatureData",
                          "System.Boolean","System.Collections.Generic.IList<System.Int32>","System.Boolean"};
 aura.distance=find_method(find_class("TrueSync","TSVector2"),"Distance","TrueSync.FP",2,vectors,true);
 aura.within=find_method(find_class("TrueSync","FP"),"op_LessThanOrEqual","System.Boolean",2,scalars,true);
 aura.kill=find_method(find_class("","AdventureActor"),"Kill","System.Boolean",7,kill_args,false);
 if(aura.kill) {
  void *flags_class=api.class_from_type(api.method_get_param(aura.kill,2));
  uint32_t alignment=0;
  if(!flags_class||api.class_value_size(flags_class,&alignment)!=sizeof(uint32_t))aura.kill=NULL;
 }
 if(!aura.kill||!aura.distance||!aura.within)log_line("Kill Aura unavailable: combat signatures do not match.");
 return aura.kill&&aura.distance&&aura.within&&vacuum.controller_class&&vacuum.instance&&vacuum.active_player&&
        vacuum.transform&&vacuum.position&&vacuum.scalar&&vacuum.monsters&&vacuum.health_field&&vacuum.alive_field;
}

static void *actor_position(void *actor) {
 bool ok;
 void *transform=invoke(vacuum.transform,actor,NULL,&ok);
 if(!ok||!transform)return NULL;
 void *position=invoke(vacuum.position,transform,NULL,&ok);
 return ok&&position?api.object_unbox(position):NULL;
}
static bool inside_aura(void *origin,void *radius,void *monster) {
 void *position=actor_position(monster);
 if(!position)return false;
 bool ok;
 void *points[]={origin,position};
 void *box=invoke(aura.distance,NULL,points,&ok);
 void *distance=ok&&box?api.object_unbox(box):NULL;
 if(!distance)return false;
 void *limits[]={distance,radius};
 box=invoke(aura.within,NULL,limits,&ok);
 bool inside=false;
 return ok&&read_box(box,&inside,sizeof(inside))&&inside;
}
static void aura_update(void *module) {
 ULONGLONG now=GetTickCount64();
 if(!module||now-aura_last_tick<200)return;
 aura_last_tick=now;
 int32_t units=read_atomic(&aura_radius);
 if(units<1||units>10)return;
 void *player=active_player();
 if(!player||!actor_alive(player))return;
 void *origin=actor_position(player);
 if(!origin)return;
 bool ok;
 void *units_arg[]={&units};
 void *box=invoke(vacuum.scalar,NULL,units_arg,&ok);
 void *radius=ok&&box?api.object_unbox(box):NULL;
 struct MonsterList monsters;
 if(!radius||!get_monsters(module,&monsters))return;

 /* Kill can remove or reorder actors synchronously. Walk the live list backwards,
    recheck its length after each action, and never act twice on the same monster in a pulse. */
 void *attempted[MAX_MONSTERS];
 int attempts=0;
 for(int32_t cursor=monsters.count;cursor>0&&on(KILL_AURA);) {
  int32_t index=--cursor;
  void *index_arg[]={&index};
  void *monster=invoke(monsters.get_item,monsters.list,index_arg,&ok);
  if(!ok)break;
  if(monster==player||!is_monster(monster)||!actor_alive(monster))continue;
  bool duplicate=false;
  for(int i=0;i<attempts;i++)if(attempted[i]==monster){duplicate=true;break;}
  if(duplicate||!inside_aura(origin,radius,monster))continue;
  if(!on(KILL_AURA))break;
  attempted[attempts++]=monster;
  uint32_t flags=0;
  bool scale_effect=true,ignore_time_scale=true,killed=false;
  void *args[]={player,NULL,&flags,NULL,&scale_effect,NULL,&ignore_time_scale};
  box=invoke(aura.kill,monster,args,&ok);
  if(!ok)break;
  if(read_box(box,&killed,sizeof(killed))&&killed)InterlockedIncrement(&frame_actions[KILL_AURA]);
  if(!monster_count(&monsters))break;
  if(cursor>monsters.count)cursor=monsters.count;
 }
}
#include "event.inc"

typedef bool (*HitFn)(void*,void*,int32_t,int32_t,void*,void*,bool*,void*,bool,bool,const void*);
typedef void (*VoidFn)(void*,const void*);
typedef void (*IntBoolFn)(void*,int32_t,bool,const void*);
typedef void (*IntFn)(void*,int32_t,const void*);
typedef void (*ValueFn)(void*,uint64_t,const void*);
typedef bool (*ToughFn)(void*,void*,int64_t,void*,const void*);
typedef void (*DamageFn)(void*,int64_t,bool,void*,const void*);
static bool hit_dispatch(int slot,void *self,void *box,int32_t attack,int32_t count,void *actor,void *ray,bool *damaged,void *prefab,bool scaled,bool ignore,const void *method) {
 record_entry(slot,method);
 HitFn origin=(HitFn)groups[slot].original;bool target=false;
 for(int i=HIT_ACTOR;i<=HIT_BULLET;i++)if(matches((enum TargetID)i,slot,method))target=true;
 if(target&&on(GOD_MODE)&&is_player(actor)){if(damaged)*damaged=false;return false;}
 if(!target||!on(MULTI_HIT)||hit_depth||!is_monster(actor))return origin(self,box,attack,count,actor,ray,damaged,prefab,scaled,ignore,method);
 int repeats=(int)read_atomic(&multi_count);if(repeats<2||repeats>50)repeats=2;
 bool result=false,any_damage=false;hit_depth++;
 for(int i=0;i<repeats;i++) {
  int32_t id=attack;
  if(i) {
   void *weapon=NULL;api.field_static_get_value(from_weapon_field,&weapon);if(!weapon)break;
   bool ok;void *id_box=invoke(weapon_attack_id,weapon,NULL,&ok);if(!ok||!read_box(id_box,&id,sizeof(id)))break;
  }
  bool current=origin(self,box,id,count,actor,ray,damaged,prefab,scaled,ignore,method);
  result=result||current;if(damaged)any_damage=any_damage||*damaged;
 }
 hit_depth--;if(damaged)*damaged=any_damage;return result;
}
static void void_dispatch(int slot,void *self,const void *method) {
 record_entry(slot,method);
 bool clear=matches(CLEAR,slot,method),drive=matches(DRIVE,slot,method);
 if(clear&&on(UNLIMITED_ENERGY))return;
 ((VoidFn)groups[slot].original)(self,method);
 if(drive&&on(MOB_VACUUM))vacuum_update(self);
}
static void intbool_dispatch(int slot,void *self,int32_t id,bool resume,const void *method) {
 record_entry(slot,method);
 if(matches(REDUCE,slot,method)&&on(NO_COOLDOWN))return;
 ((IntBoolFn)groups[slot].original)(self,id,resume,method);
}
static void int_dispatch(int slot,void *self,int32_t id,const void *method) {
 record_entry(slot,method);
 if(matches(RESET,slot,method)&&on(NO_COOLDOWN))return;
 ((IntFn)groups[slot].original)(self,id,method);
}
static void value_dispatch(int slot,void *self,uint64_t value,const void *method) {
 record_entry(slot,method);
 if(matches(SET_ENERGY,slot,method)&&on(UNLIMITED_ENERGY)) {
  bool ok;void *box=invoke(total_energy,self,NULL,&ok);uint64_t full;
  if(ok&&read_box(box,&full,sizeof(full)))value=full;
 }
 ((ValueFn)groups[slot].original)(self,value,method);
}
static bool toughness_dispatch(int slot,void *self,void *from,int64_t damage,void *tags,const void *method) {
 record_entry(slot,method);
 if(matches(TOUGHNESS,slot,method)&&on(INSTANT_BREAK)&&damage>0&&is_player(from)) {
  bool ok;void *box=invoke(toughness_value,self,NULL,&ok);int64_t current;
  if(ok&&read_box(box,&current,sizeof(current))&&current>damage)damage=current;
 }
 return ((ToughFn)groups[slot].original)(self,from,damage,tags,method);
}
static void damage_dispatch(int slot,void *self,int64_t damage,bool flag,void *data,const void *method) {
 record_entry(slot,method);
 if(matches(REAL_DAMAGE,slot,method)&&on(GOD_MODE)&&is_player(self))return;
 ((DamageFn)groups[slot].original)(self,damage,flag,data,method);
}

/* Per-entry wrappers preserve a known trampoline even if MethodInfo is NULL or
 * the intercepted entry is a shared interpreter thunk for unrelated methods. */

/* Profile-specific telemetry only: Execute(MethodInfo*, StackObject*, void*).
 * All observed arguments and return storage are passed through unchanged.
 * Called only after main.c verifies the complete GameAssembly SHA-256. */
typedef void (*InterpreterFn)(const void *,void *,void *);
static InterpreterFn interpreter_original;
static volatile LONG interpreter_calls,interpreter_targets[TARGET_COUNT];
static void interpreter_probe(const void *method,void *args,void *result) {
 InterlockedIncrement(&interpreter_calls);
 for(int i=0;i<TARGET_COUNT;i++)if(method&&method==targets[i].method)
  InterlockedIncrement(&interpreter_targets[i]);
 interpreter_original(method,args,result);
}
bool install_interpreter_probe(HMODULE game) {
 static const unsigned char prologue[]={0x4c,0x89,0x44,0x24,0x18,0x55,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57};
 unsigned char *entry=(unsigned char*)game+0x64e270;
 if(memcmp(entry,prologue,sizeof(prologue))) {
  log_line("INTERPRETER PROBE unavailable: profile prologue mismatch");return false;
 }
 void *original=NULL;
 MH_STATUS status=MH_CreateHook(entry,(void*)interpreter_probe,&original);
 if(status!=MH_OK){log_line("INTERPRETER PROBE create failed: %s",MH_StatusToString(status));return false;}
 memcpy(&interpreter_original,&original,sizeof(original));
 status=MH_EnableHook(entry);
 log_line("INTERPRETER PROBE: %s (telemetry only; no gameplay changes)",MH_StatusToString(status));
 return status==MH_OK;
}
/* EnterFrame(frameGroup, MethodInfo, StackObject*): verified at nine
 * internal managed-call sites in the hash-locked profile. StackObject is 8 bytes.
 * Do not skip allocation, alter frame metadata, or emulate return opcodes. */
typedef void *(*EnterFrameFn)(void *,const void *,void *);
static EnterFrameFn enter_frame_original;
static volatile LONG frame_targets[TARGET_COUNT],frame_entry_calls;
static _Thread_local int frame_callback_depth;
static void *enter_frame_hook(void *group,const void *method,void *args) {
 InterlockedIncrement(&frame_entry_calls);
 int id=-1;
 for(int i=0;i<TARGET_COUNT;i++)if(method&&method==targets[i].method){id=i;break;}
 if(id>=0)InterlockedIncrement(&frame_targets[id]);
 if(args&&!frame_callback_depth) {
  frame_callback_depth++;
  unsigned char *slots=args;void *self=NULL;memcpy(&self,slots,sizeof(self));
  event_frame(method,args);
  if(id==SET_ENERGY&&on(UNLIMITED_ENERGY)) {
   bool ok;uint64_t full;void *box=invoke(total_energy,self,NULL,&ok);
   if(ok&&read_box(box,&full,sizeof(full))){memcpy(slots+8,&full,sizeof(full));InterlockedIncrement(&frame_actions[UNLIMITED_ENERGY]);}
  }
  if(id==REAL_DAMAGE) {
   int64_t damage;memcpy(&damage,slots+8,sizeof(damage));
   if(damage>0&&on(GOD_MODE)&&is_player(self)) {
    int64_t zero=0;memcpy(slots+8,&zero,sizeof(zero));InterlockedIncrement(&frame_actions[GOD_MODE]);
   } else if(damage>0&&on(MULTI_HIT)&&is_monster(self)) {
    LONG factor=read_atomic(&multi_count);
    if(factor>=2&&factor<=50) {
     int64_t scaled=damage>INT64_MAX/factor?INT64_MAX:damage*factor;
     memcpy(slots+8,&scaled,sizeof(scaled));InterlockedIncrement(&frame_actions[MULTI_HIT]);
    }
   }
  }
  if(id==UPDATE_CD&&on(NO_COOLDOWN)) {
   bool ok;invoke(reset_all_cd,self,NULL,&ok);
   if(ok)InterlockedIncrement(&frame_actions[NO_COOLDOWN]);
  }
  if(id==DRIVE) {
   if(on(KILL_AURA))aura_update(self);
   if(on(MOB_VACUUM))vacuum_update(self);
  }
  frame_callback_depth--;
 }
 return enter_frame_original(group,method,args);
}
bool install_frame_backend(HMODULE game) {
 static const unsigned char signature[]={0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x48,0x89,0x7c,0x24,0x18,0x41,0x56};
 unsigned char *entry=(unsigned char*)game+0x64e1c0;
 if(memcmp(entry,signature,sizeof(signature))){backend_error=SV_FRAME_PROFILE_MISMATCH;log_line("FRAME backend profile mismatch");return false;}
 void *original=NULL;MH_STATUS status=MH_CreateHook(entry,(void*)enter_frame_hook,&original);
 hook_status=(int)status;
 if(status!=MH_OK){backend_error=SV_FRAME_CREATE_FAILED;log_line("FRAME hook create failed: %s",MH_StatusToString(status));return false;}
 memcpy(&enter_frame_original,&original,sizeof(original));
 status=MH_EnableHook(entry);
 hook_status=(int)status;
 log_line("FRAME backend: %s; energy, damage, cooldown reset, vacuum and kill aura",MH_StatusToString(status));
 if(status!=MH_OK){backend_error=SV_FRAME_ENABLE_FAILED;return false;}
 /* Existing native bridge coverage was unsuccessful in the supplied runtime logs. */
 for(int i=0;i<FEATURE_COUNT;i++)InterlockedExchange(&capabilities[i],0);
 InterlockedExchange(&capabilities[UNLIMITED_ENERGY],targets[SET_ENERGY].method&&total_energy);
 InterlockedExchange(&capabilities[GOD_MODE],targets[REAL_DAMAGE].method!=NULL);
 InterlockedExchange(&capabilities[MULTI_HIT],targets[REAL_DAMAGE].method!=NULL);
 InterlockedExchange(&capabilities[NO_COOLDOWN],targets[UPDATE_CD].method&&reset_all_cd);
 InterlockedExchange(&capabilities[MOB_VACUUM],targets[DRIVE].method&&frame_vacuum_ready);
 InterlockedExchange(&capabilities[KILL_AURA],targets[DRIVE].method&&frame_aura_ready);
 for(int i=0;i<FEATURE_COUNT;i++)log_line("FRAME capability %d: %s",i,read_atomic(&capabilities[i])?"enabled for testing":"disabled");
 return true;
}
static bool executable(void *entry) {
 MEMORY_BASIC_INFORMATION m;
 if(!entry||!VirtualQuery(entry,&m,sizeof(m))||m.State!=MEM_COMMIT||m.Protect&PAGE_GUARD)return false;
 return (m.Protect&(PAGE_EXECUTE|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY))!=0;
}
bool initialize_backend(void) {
 player_class=find_class("","PlayerAdventureActor");monster_class=find_class("","MonsterAdventureActor");
 if(!player_class||!monster_class){backend_error=!player_class?SV_PLAYER_CLASS_MISSING:SV_MONSTER_CLASS_MISSING;log_line("Player/monster class not found; no hooks installed.");return false;}
 void *skill=find_class("","SkillInfo"),*tough=find_class("","MonsterToughnessInfo");
 total_energy=method0(skill,"get_totalEnergy","TrueSync.FDP");
 toughness_value=method0(tough,"get_toughness","System.Int64");
 weapon_attack_id=method0(find_class("","AdventureWeapon"),"get_uniqueAttackId","System.Int32");
 from_weapon_field=find_field(find_class("","AdventureActor"),"fromWeaponTemp","AdventureWeapon",true);
 reset_all_cd=method0(find_class("","PlayerSkillCd"),"ResetAllSkillCD","System.Void");
 setup_event();
 frame_vacuum_ready=setup_vacuum();
 frame_aura_ready=setup_aura();
 for(int i=0;i<TARGET_COUNT;i++) {
  struct Target *t=&targets[i];void *klass=find_class("",t->type);
  t->method=find_method(klass,t->name,t->ret,t->count,t->params,false);
  if(!t->method){log_line("UNAVAILABLE %s.%s: signature not found",t->type,t->name);log_candidate_methods(klass,t->name);continue;}
  if(i==SET_ENERGY) {
   const void *value_type=api.method_get_param(t->method,0);uint32_t alignment=0;
   void *value_class=api.class_from_type(value_type);
   if(!value_class||api.class_value_size(value_class,&alignment)!=8) {
    log_line("UNAVAILABLE energy: FDP is not an 8-byte value; no setter hook installed.");t->method=NULL;continue;
   }
  }
  void *entry=*(void *const *)t->method;
  if(!executable(entry)){log_line("UNAVAILABLE %s.%s: no executable native/interpreter entry",t->type,t->name);t->method=NULL;continue;}
  int g;
  for(g=0;g<group_count;g++)if(groups[g].entry==entry)break;
  if(g==group_count) {
   if(g>=MAX_GROUPS){t->method=NULL;continue;}
   groups[g].entry=entry;groups[g].abi=t->abi;group_count++;
  } else if(groups[g].abi!=t->abi)groups[g].conflict=true;
  t->group=g;log_line("RESOLVED %s.%s: MethodInfo=%p entry=%p group=%d",t->type,t->name,t->method,entry,g);
 }
 MH_STATUS status=MH_Initialize();hook_status=(int)status;if(status!=MH_OK){backend_error=SV_MINHOOK_INIT_FAILED;log_line("MinHook init failed: %s",MH_StatusToString(status));return false;}
 log_line("Native bridge hooks omitted; gameplay uses internal frame backend.");
 return true;
}
void report_observed_calls(void) {
 static ULONGLONG action_report;
 ULONGLONG action_now=GetTickCount64();
 if(action_now-action_report>=10000) {
  action_report=action_now;
  log_line("FRAME ACTIONS energy=%ld god_zero_damage=%ld damage_scaled=%ld cooldown_resets=%ld monsters_moved=%ld",(long)read_atomic(&frame_actions[UNLIMITED_ENERGY]),(long)read_atomic(&frame_actions[GOD_MODE]),(long)read_atomic(&frame_actions[MULTI_HIT]),(long)read_atomic(&frame_actions[NO_COOLDOWN]),(long)read_atomic(&frame_actions[MOB_VACUUM]));
 }
 static bool frame_reported[TARGET_COUNT];
 for(int i=0;i<TARGET_COUNT;i++)if(!frame_reported[i]&&read_atomic(&frame_targets[i])) {
  frame_reported[i]=true;log_line("FRAME TARGET %s.%s calls=%ld",targets[i].type,targets[i].name,(long)read_atomic(&frame_targets[i]));
 }
 static bool interpreter_reported[TARGET_COUNT];
 static LONG last_interpreter_calls;
 LONG current=read_atomic(&interpreter_calls);
 if(current!=last_interpreter_calls){
  last_interpreter_calls=current;
  static ULONGLONG last_report;
  ULONGLONG now=GetTickCount64();
  if(now-last_report>=10000){last_report=now;log_line("INTERPRETER calls=%ld",(long)current);}
 }
 for(int i=0;i<TARGET_COUNT;i++)if(!interpreter_reported[i]&&read_atomic(&interpreter_targets[i])) {
  interpreter_reported[i]=true;
  log_line("INTERPRETER TARGET %s.%s calls=%ld",targets[i].type,targets[i].name,(long)read_atomic(&interpreter_targets[i]));
 }

 static bool reported[TARGET_COUNT];
 static bool entry_reported[MAX_GROUPS],sample_reported[MAX_GROUPS],null_reported[MAX_GROUPS];
 for(int g=0;g<group_count;g++) {
  LONG calls=read_atomic(&groups[g].entry_calls),nulls=read_atomic(&groups[g].null_methods);
  void *sample=InterlockedCompareExchangePointer(&groups[g].sample_method,NULL,NULL);
  if(calls&&!entry_reported[g]){entry_reported[g]=true;log_line("ENTRY OBSERVED group=%d entry=%p calls=%ld",g,groups[g].entry,(long)calls);}
  if(sample&&!sample_reported[g]){sample_reported[g]=true;log_line("ENTRY SAMPLE group=%d MethodInfo_argument=%p (address only; not dereferenced)",g,sample);}
  if(nulls&&!null_reported[g]){null_reported[g]=true;log_line("ENTRY NULL METHODINFO group=%d null_calls=%ld",g,(long)nulls);}
 }
 for(int i=0;i<TARGET_COUNT;i++)if(!reported[i]&&read_atomic(&targets[i].observed)) {
  reported[i]=true;log_line("OBSERVED target call: %s.%s",targets[i].type,targets[i].name);
 }
}
int observed_target_count(void) {
 int count=0;for(int i=0;i<TARGET_COUNT;i++)if(read_atomic(&targets[i].observed)||read_atomic(&frame_targets[i]))count++;
 return count;
}
LONG total_entry_calls(void) {
 LONG count=read_atomic(&frame_entry_calls);for(int i=0;i<group_count;i++) {
  LONG n=read_atomic(&groups[i].entry_calls);
  if(n>0&&count<=LONG_MAX-n)count+=n;
 }
 return count;
}
