/*
 * Copyright (C) 2020-2026 Ole André Vadla Ravnås <oleavr@nowsecure.com>
 *
 * Licence: wxWindows Library Licence, Version 3.1
 */

#ifndef __GUM_QUICK_MACROS_H__
#define __GUM_QUICK_MACROS_H__

#include "gumquickvalue.h"

/* Internal call frame: public GumQuickCall is strictly the first member
 * (C11 §6.7.2.1p15 layout-compatible) so _args never leaks into public headers. */
typedef struct _GumQuickCallFrame GumQuickCallFrame;

struct _GumQuickCallFrame
{
  GumQuickCall pub;
  GumQuickArgs * args;
};

static inline GumQuickArgs *
_gum_quick_call_get_args (GumQuickCall * call)
{
  return (call != NULL) ? ((GumQuickCallFrame *) call)->args : NULL;
}

#define GUMJS_DECLARE_CONSTRUCTOR(N) \
    static JSValue N (JSContext * ctx, JSValueConst this_val, int argc, \
        JSValueConst * argv);
#define GUMJS_DECLARE_FINALIZER(N) \
    static void N (JSRuntime * rt, JSValue val);
#define GUMJS_DECLARE_GC_MARKER(N) \
    static void N (JSRuntime * rt, JSValueConst val, JS_MarkFunc * mark_func);
#define GUMJS_DECLARE_FUNCTION(N) \
    static JSValue N (JSContext * ctx, JSValueConst this_val, int argc, \
        JSValueConst * argv);
#define GUMJS_DECLARE_GETTER(N) \
    static JSValue N (JSContext * ctx, JSValueConst this_val);
#define GUMJS_DECLARE_SETTER(N) \
    static JSValue N (JSContext * ctx, JSValueConst this_val, JSValueConst val);

#define GUMJS_DEFINE_CONSTRUCTOR(N) \
    static JSValue N##_impl (JSContext * ctx, JSValueConst new_target, \
        GumQuickArgs * args, GumQuickCore * core); \
    \
    static JSValue \
    N (JSContext * ctx, \
       JSValueConst new_target, \
       int argc, \
       JSValueConst * argv) \
    { \
      JSValue result; \
      GumQuickCore * core; \
      GumQuickArgs args; \
      \
      core = JS_GetContextOpaque (ctx); \
      _gum_quick_args_init (&args, ctx, argc, argv, core); \
      \
      result = N##_impl (ctx, new_target, &args, core); \
      \
      _gum_quick_args_destroy (&args); \
      \
      return result; \
    } \
    \
    static JSValue \
    N##_impl (JSContext * ctx, \
              JSValueConst new_target, \
              GumQuickArgs * args, \
              GumQuickCore * core)
#define GUMJS_DEFINE_FINALIZER(N) \
    static void N##_impl (JSRuntime * rt, JSValue val, GumQuickCore * core); \
    \
    static void \
    N (JSRuntime * rt, \
       JSValue val) \
    { \
      GumQuickCore * core = JS_GetRuntimeOpaque (rt); \
      \
      N##_impl (rt, val, core); \
    } \
    \
    static void \
    N##_impl (JSRuntime * rt, \
              JSValue val, \
              GumQuickCore * core)
#define GUMJS_DEFINE_GC_MARKER(N) \
    static void N##_impl (JSRuntime * rt, JSValueConst val, \
        JS_MarkFunc * mark_func, GumQuickCore * core); \
    \
    static void \
    N (JSRuntime * rt, \
       JSValueConst val, \
       JS_MarkFunc * mark_func) \
    { \
      GumQuickCore * core = JS_GetRuntimeOpaque (rt); \
      \
      N##_impl (rt, val, mark_func, core); \
    } \
    \
    static void \
    N##_impl (JSRuntime * rt, \
              JSValueConst val, \
              JS_MarkFunc * mark_func, \
              GumQuickCore * core)
#define GUMJS_DEFINE_FUNCTION(N) \
    static JSValue N##_impl (JSContext * ctx, JSValueConst this_val, \
        GumQuickArgs * args, GumQuickCore * core); \
    \
    static JSValue \
    N (JSContext * ctx, \
       JSValueConst this_val, \
       int argc, \
       JSValueConst * argv) \
    { \
      JSValue result; \
      GumQuickCore * core; \
      GumQuickArgs args; \
      \
      core = JS_GetContextOpaque (ctx); \
      _gum_quick_args_init (&args, ctx, argc, argv, core); \
      \
      result = N##_impl (ctx, this_val, &args, core); \
      \
      _gum_quick_args_destroy (&args); \
      \
      return result; \
    } \
    \
    static JSValue \
    N##_impl (JSContext * ctx, \
              JSValueConst this_val, \
              GumQuickArgs * args, \
              GumQuickCore * core)
#define GUMJS_DEFINE_ASYNC_FUNCTION(N) \
    static JSValue N##_impl (JSContext * ctx, JSValueConst this_val, \
        GumQuickArgs * args, GumQuickCore * core); \
    \
    static JSValue \
    N (JSContext * ctx, \
       JSValueConst this_val, \
       int argc, \
       JSValueConst * argv) \
    { \
      JSValue result; \
      GumQuickCore * core; \
      GumQuickArgs args; \
      \
      core = JS_GetContextOpaque (ctx); \
      _gum_quick_args_init (&args, ctx, argc, argv, core); \
      \
      result = N##_impl (ctx, this_val, &args, core); \
      \
      _gum_quick_args_destroy (&args); \
      \
      if (JS_IsException (result)) \
        return _gum_quick_promise_reject_current_exception (ctx); \
      return result; \
    } \
    \
    static JSValue \
    N##_impl (JSContext * ctx, \
              JSValueConst this_val, \
              GumQuickArgs * args, \
              GumQuickCore * core)
#define GUMJS_DEFINE_GETTER(N) \
    static JSValue N##_impl (JSContext * ctx, JSValueConst this_val, \
        GumQuickCore * core); \
    \
    static JSValue \
    N (JSContext * ctx, \
       JSValueConst this_val) \
    { \
      GumQuickCore * core = JS_GetContextOpaque (ctx); \
      \
      return N##_impl (ctx, this_val, core); \
    } \
    \
    static JSValue \
    N##_impl (JSContext * ctx, \
              JSValueConst this_val, \
              GumQuickCore * core)
#define GUMJS_DEFINE_SETTER(N) \
    static JSValue N##_impl (JSContext * ctx, JSValueConst this_val, \
        JSValueConst val, GumQuickCore * core); \
    \
    static JSValue \
    N (JSContext * ctx, \
       JSValueConst this_val, \
       JSValueConst val) \
    { \
      GumQuickCore * core = JS_GetContextOpaque (ctx); \
      \
      return N##_impl (ctx, this_val, val, core); \
    } \
    \
    static JSValue \
    N##_impl (JSContext * ctx, \
              JSValueConst this_val, \
              JSValueConst val, \
              GumQuickCore * core)

/* Zero-allocation stack GumQuickCallFrame bridge for built-in GUMJS_DEFINE_* bindings.
 * Declares `GumQuickCall * const <call_var>` pointing to the stack frame's public header. */
#define GUMJS_MAKE_CALL(call_var) \
    GumQuickCallFrame call_var##_frame_ = { \
      .pub = { \
        .vm = core->vm, \
        .ctx = ctx, \
        .this_val = this_val, \
        .argc = args->count, \
        .argv = args->elements, \
      }, \
      .args = args, \
    }; \
    GumQuickCall * const call_var = &call_var##_frame_.pub

#endif
