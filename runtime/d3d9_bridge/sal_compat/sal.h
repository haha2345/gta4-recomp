/*
 * runtime/d3d9_bridge/sal_compat/sal.h
 *
 * Minimal no-op SAL annotation compatibility header so Microsoft's official
 * MIT-licensed DirectXMath headers compile cleanly on Linux/Android Clang & GCC.
 */
#pragma once

#ifndef _In_
#define _In_
#endif
#ifndef _In_opt_
#define _In_opt_
#endif
#ifndef _In_reads_
#define _In_reads_(n)
#endif
#ifndef _In_reads_bytes_
#define _In_reads_bytes_(n)
#endif
#ifndef _Out_
#define _Out_
#endif
#ifndef _Out_opt_
#define _Out_opt_
#endif
#ifndef _Out_writes_
#define _Out_writes_(n)
#endif
#ifndef _Out_writes_bytes_
#define _Out_writes_bytes_(n)
#endif
#ifndef _Inout_
#define _Inout_
#endif
#ifndef _Inout_opt_
#define _Inout_opt_
#endif
#ifndef _Use_decl_annotations_
#define _Use_decl_annotations_
#endif
#ifndef _Success_
#define _Success_(expr)
#endif
#ifndef _Analysis_assume_
#define _Analysis_assume_(expr)
#endif
