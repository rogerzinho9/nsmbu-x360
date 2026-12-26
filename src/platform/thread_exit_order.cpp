// A thread that ends has its thread_local objects destroyed, by the C++ library, and their memory freed, by the
// compiler's; each hangs on a pthread key, and xsdk runs the keys' destructors in the order the keys were made. The
// memory's is made by the first thread_local touched, and so before the objects': they were destroyed in freed memory,
// which crashed when something else had taken it. Asking for an object's destruction makes that key, so do it first.
extern "C" int __cxa_thread_atexit(void (*destroy)(void *), void *object, void *module);

[[gnu::constructor(101)]] static void make_objects_key_first()
{
	(void)__cxa_thread_atexit([](void *) {}, nullptr, nullptr);
}
