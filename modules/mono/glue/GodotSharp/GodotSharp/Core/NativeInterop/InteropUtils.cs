using System;
using System.Runtime.InteropServices;
using Godot.Bridge;

// ReSharper disable InconsistentNaming

namespace Godot.NativeInterop
{
    internal static class InteropUtils
    {
        // Native code visits a handle synchronously under its lock. Only the managed reference escapes.
        [ThreadStatic] private static object _captured;
        [ThreadStatic] private static GodotObject _disposing;

        [UnmanagedCallersOnly]
        private static godot_bool Capture(IntPtr handle)
        {
            _captured = GCHandle.FromIntPtr(handle).Target;
            return (_captured != null).ToGodotBool();
        }

        [UnmanagedCallersOnly]
        private static godot_bool Owns(IntPtr handle)
        {
            object target = GCHandle.FromIntPtr(handle).Target;
            return (target == null || ReferenceEquals(target, _disposing)).ToGodotBool();
        }

        internal static unsafe IntPtr CaptureCallback => (IntPtr)(delegate* unmanaged<IntPtr, godot_bool>)&Capture;

        internal static object TakeCaptured()
        {
            var result = _captured;
            _captured = null;
            return result;
        }

        public static GodotObject UnmanagedGetManaged(IntPtr unmanaged)
        {
            if (unmanaged == IntPtr.Zero)
                return null;

            NativeFuncs.godotsharp_internal_capture_managed(unmanaged, CaptureCallback);
            return (GodotObject)TakeCaptured();
        }

        internal static unsafe void DisposeObject(GodotObject owner, IntPtr ptr, bool refCounted, bool isFinalizer)
        {
            var previous = _disposing;
            _disposing = owner;
            try
            {
                NativeFuncs.godotsharp_internal_object_disposed(ptr,
                    (IntPtr)(delegate* unmanaged<IntPtr, godot_bool>)&Owns,
                    refCounted.ToGodotBool(), isFinalizer.ToGodotBool());
            }
            finally
            {
                _disposing = previous;
            }
        }

        public static void TieManagedToUnmanaged(GodotObject managed, IntPtr unmanaged,
            StringName nativeName, bool refCounted, Type type, Type nativeType)
        {
            var gcHandle = refCounted ?
                CustomGCHandle.AllocWeak(managed) :
                CustomGCHandle.AllocStrong(managed, type);

            if (type == nativeType)
            {
                var nativeNameSelf = (godot_string_name)nativeName.NativeValue;
                NativeFuncs.godotsharp_internal_tie_native_managed_to_unmanaged(
                    GCHandle.ToIntPtr(gcHandle), unmanaged, nativeNameSelf, refCounted.ToGodotBool());
                GC.KeepAlive(nativeName);
            }
            else
            {
                unsafe
                {
                    // We don't dispose `script` ourselves here.
                    // `tie_user_managed_to_unmanaged` does it for us to avoid another P/Invoke call.
                    godot_ref script;
                    ScriptManagerBridge.GetOrLoadOrCreateScriptForType(type, &script);

                    // IMPORTANT: This must be called after GetOrCreateScriptBridgeForType
                    NativeFuncs.godotsharp_internal_tie_user_managed_to_unmanaged(
                        GCHandle.ToIntPtr(gcHandle), unmanaged, &script, refCounted.ToGodotBool());
                }
            }
        }

        public static void TieManagedToUnmanagedWithPreSetup(GodotObject managed, IntPtr unmanaged,
            Type type, Type nativeType)
        {
            if (type == nativeType)
                return;

            var strongGCHandle = CustomGCHandle.AllocStrong(managed);
            NativeFuncs.godotsharp_internal_tie_managed_to_unmanaged_with_pre_setup(
                GCHandle.ToIntPtr(strongGCHandle), unmanaged);
        }

        public static GodotObject EngineGetSingleton(string name)
        {
            using godot_string src = Marshaling.ConvertStringToNative(name);
            return UnmanagedGetManaged(NativeFuncs.godotsharp_engine_get_singleton(src));
        }
    }
}
