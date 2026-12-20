using System;
using System.Reflection;

namespace Samples
{
    public sealed class Calculator
    {
        public int Bias = 7;
        public static int Scale = 3;
        private int Extra = 1;
        public int Apply(int n) { return n * Scale + Bias + Extra; }
        public string Apply(string s) { return s + "!"; }
        public static int Twice(int n) { return n * 2; }
        public void Throw() { throw new InvalidOperationException("wrapped"); }
    }

    class Reflection
    {
        static int Main(string[] args)
        {
            Type t = typeof(Calculator);
            if (t.FullName != "Samples.Calculator" || t.Name != "Calculator" || t.Namespace != "Samples")
                return 70;
            if (Type.GetType(t.FullName) != t || Type.GetType("Samples.Missing") != null) return 71;
            if (typeof(int).FullName != "System.Int32" || !typeof(int).IsValueType || !typeof(int).IsPrimitive)
                return 72;
            if (!typeof(int[]).IsArray || typeof(int[]).GetElementType() != typeof(int)) return 73;
            if (!t.IsClass || !typeof(object).IsAssignableFrom(t) || t.IsAssignableFrom(typeof(string))) return 74;
            Assembly owner = Assembly.GetExecutingAssembly();
            if (owner != Assembly.GetEntryAssembly() || t.Assembly != owner || owner.GetType(t.FullName) != t)
                return 75;
            if (owner.GetType("Samples.Absent") != null || t.GetMethod("Unused") != null) return 76;
            try { owner.GetType("Samples.Absent", true); return 77; } catch (TypeLoadException) { }
            object target = Activator.CreateInstance(t);
            if (target.GetType() != t || !t.IsInstanceOfType(target) || t.IsInstanceOfType("no")) return 78;
            if (t.GetField("Extra") != null || t.GetField("Missing") != null) return 79;
            FieldInfo bias = t.GetField("Bias");
            if (bias.Name != "Bias" || bias.FieldType != typeof(int) || (int)bias.GetValue(target) != 7) return 80;
            bias.SetValue(target, 10);
            if (t.GetField("Scale").GetValue(null).GetType() != typeof(int)) return 81;
            try { t.GetMethod("Apply"); return 82; } catch (AmbiguousMatchException) { }
            MethodInfo apply = t.GetMethod("Apply", new Type[] {typeof(int)});
            if (apply == null || apply.ReturnType != typeof(int) || apply.IsStatic || apply.DeclaringType != t)
                return 83;
            if (t.GetMethod("Apply", new Type[] {typeof(long)}) != null) return 84;
            try { apply.Invoke(target, new object[0]); return 85; } catch (TargetParameterCountException) { }
            try { apply.Invoke(null, new object[] {1}); return 86; } catch (TargetException) { }
            try { apply.Invoke(target, new object[] {"bad"}); return 87; } catch (ArgumentException) { }
            try { t.GetMethod("Throw").Invoke(target, null); return 88; }
            catch (TargetInvocationException e)
            {
                if (!(e.InnerException is InvalidOperationException) || e.InnerException.Message != "wrapped") return 89;
            }
            GC.Collect();
            int value = (int)apply.Invoke(target, new object[] {int.Parse(args[0])});
            MethodInfo twice = t.GetMethod("Twice");
            if (!twice.IsStatic) return 90;
            int result = (int)twice.Invoke(null, new object[] {value});
            string label = (string)t.GetMethod("Apply", new Type[] {typeof(string)}).Invoke(target, new object[] {t.Name});
            Console.WriteLine("{0} {1} {2}", label, value, result);
            return result & 63;
        }
    }
}
