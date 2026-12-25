//==============================================================================
//
//  vita_xsh_cg.cpp -- Xbox shader assembly to Cg (see vita_xsh_cg.hpp)
//
//  What the assembly means, and so what each line here writes:
//
//  Vertex (xvs.1.1, the NV2A form of vs.1.1)
//    registers   v0-v3 inputs (v4-v15 read as 0,0,0,1), r0-r11 temporaries, c-96..c95 constants,
//                a0.x address register, oPos/oD0/oD1/oT0-oT3 outputs
//    sources     swizzle .xyzw, a shorter swizzle repeats its last letter
//                (.xy = .xyyy), "-" negates; c[a0.x+n] is relative
//    rcp, rsq    work on one component and write it to every component
//                written; rsq uses the absolute value
//    sge, slt    per component, 1.0 or 0.0
//    mov a0.x    rounds to the nearest integer (bone indices are whole
//                numbers stored as floats)
//    oD0, oD1    clamped to [0,1] on the way to the pixel shader
//
//  Pixel (xps.1.1, the NV2A register combiners)
//    registers   t0-t3 textures, v0-v1 colours, r0-r1 temporaries, c0-c15
//                constants (the fragments use c0-c7, the stitcher's tint c11),
//                zero; v and t can be written as temporaries
//    "+"         pairs two instructions (colour and alpha halves); both read
//                their sources before either writes
//    sources     .a repeats alpha, .rgb leaves the colour, .b is blue for an
//                alpha result and the whole colour for a colour result,
//                "-" negates, "1-" inverts, _bias subtracts 0.5, _bx2 maps
//                [0,1] to [-1,1], _sat clamps to [0,1]
//    results     _x2 / _x4 / _d2 scale, _sat clamps to [0,1]; any other
//                combiner result is held in [-1,1] (see CombinerResult)
//    cnd         src0.a > 0.5 ? src1 : src2
//    lrp         src0*src1 + (1-src0)*src2
//    xfc A,B,C,D,E,F,G  final combiner: rgb = A*B + (1-A)*C + D, alpha = G,
//                with "prod" = E*F and "sum" = r0 + v1 available as A..D;
//                every input is clamped to [0,1] before use (an inverted
//                input is 1 - clamped value)
//
//  Sources: the fragment headers and comments in Apps/GameApp/media, which
//  name each register's role, and the Xbox shader manager that stitches them
//  (Support/Render/shader_mgr.inl, GetShader).
//
//==============================================================================

#include "vita_xsh_cg.hpp"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace
{

enum
{
    MAX_INSTR   = 512,
    MAX_OPS     = 7,        // xfc has seven
    LINE_LEN    = 256,
};

// Output registers, in operand.index for kind 'o'.
enum { OUT_POS, OUT_D0, OUT_D1, OUT_T0 };

struct operand
{
    char    kind;           // v r c a t o, z = zero, p = prod, s = sum
    int     index;
    int     rel;            // c[a0.x + index]
    int     neg, invert, bias, bx2, sat;
    char    swz[5];         // source: four letters of xyzw; destination: the write mask ("" = all)
};

struct instr
{
    char    op[8];
    int     x2, x4, d2, sat;
    int     coissue;        // runs together with the instruction before it
    int     nops;
    operand o[MAX_OPS];
    int     line;
};

struct program
{
    int     pixel;
    int     n;
    instr   ins[MAX_INSTR];

    // what the program reads, for the declarations
    int     v_used[4];
    int     c_used[192];    // Xbox c-96..c95 at [n + 96]
    int     rel;
    int     t_sampled[4];
    int     prod, sum;
    int     xfc;            // has a final combiner: it gives the colour
};

struct writer
{
    char*   p;
    int     left;
    int     overflow;
};

void Write( writer& w, const char* fmt, ... )
{
    if( w.overflow )
        return;
    va_list a;
    va_start( a, fmt );
    int n = vsnprintf( w.p, w.left, fmt, a );
    va_end( a );
    if( n < 0 || n >= w.left )
    {
        w.overflow = 1;
        return;
    }
    w.p    += n;
    w.left -= n;
}

void Error( char* err, int err_size, int line, const char* fmt, ... )
{
    if( !err || err_size <= 0 )
        return;
    int n = snprintf( err, err_size, "line %d: ", line );
    if( n < 0 || n >= err_size )
        return;
    va_list a;
    va_start( a, fmt );
    vsnprintf( err + n, err_size - n, fmt, a );
    va_end( a );
}

const char* SkipSpace( const char* s )
{
    while( *s && isspace( (unsigned char)*s ) )
        s++;
    return s;
}

// Copy s to d without leading and trailing white space.
void Trim( char* d, const char* s, int len )
{
    s = SkipSpace( s );
    int n = (int)strlen( s );
    if( n >= len )
        n = len - 1;
    while( n > 0 && isspace( (unsigned char)s[n - 1] ) )
        n--;
    memcpy( d, s, n );
    d[n] = 0;
}

bool StartsWith( const char* s, const char* p )
{
    return strncmp( s, p, strlen( p ) ) == 0;
}

char SwizzleLetter( char c )
{
    switch( c )
    {
        case 'x': case 'r': return 'x';
        case 'y': case 'g': return 'y';
        case 'z': case 'b': return 'z';
        case 'w': case 'a': return 'w';
    }
    return 0;
}

// One operand, already trimmed. Returns NULL or the reason it is not valid.
const char* ParseOperand( const char* s, int pixel, int dest, operand& o )
{
    memset( &o, 0, sizeof(o) );
    if( *s == '-' )
    {
        o.neg = 1;
        s++;
    }
    if( s[0] == '1' && s[1] == '-' )
    {
        o.invert = 1;
        s += 2;
    }

    // register
    if( StartsWith( s, "oPos" ) )       { o.kind = 'o'; o.index = OUT_POS; s += 4; }
    else if( StartsWith( s, "oD" ) )    { o.kind = 'o'; o.index = OUT_D0 + (s[2] - '0'); s += 3; if( s[-1] < '0' || s[-1] > '1' ) return "bad oD register"; }
    else if( StartsWith( s, "oT" ) )    { o.kind = 'o'; o.index = OUT_T0 + (s[2] - '0'); s += 3; if( s[-1] < '0' || s[-1] > '3' ) return "bad oT register"; }
    else if( StartsWith( s, "zero" ) )  { o.kind = 'z'; s += 4; }
    // Vita extension (R6b): vT0..vT3 read a pixel program's texture coordinate itself
    else if( StartsWith( s, "vT" ) )    { o.kind = 'q'; o.index = s[2] - '0'; s += 3; if( s[-1] < '0' || s[-1] > '3' ) return "bad vT register"; }
    else if( StartsWith( s, "prod" ) )  { o.kind = 'p'; s += 4; }
    else if( StartsWith( s, "sum" ) )   { o.kind = 's'; s += 3; }
    else if( StartsWith( s, "c[" ) )
    {
        // c[a0.x+n] or c[a0.x-n] or c[a0.x]; c[n] and c[-n] are plain constants (VS0020)
        s += 2;
        s = SkipSpace( s );
        if( isdigit( (unsigned char)*s ) || *s == '-' )
        {
            int sign = 1, n = 0;
            if( *s == '-' )
            {
                sign = -1;
                s++;
            }
            if( !isdigit( (unsigned char)*s ) )
                return "bad constant index";
            while( isdigit( (unsigned char)*s ) )
                n = n * 10 + (*s++ - '0');
            s = SkipSpace( s );
            if( *s != ']' )
                return "missing ]";
            s++;
            o.kind  = 'c';
            o.index = sign * n;
            goto modifiers;
        }
        if( !StartsWith( s, "a0.x" ) )
            return "relative address is not a0.x";
        s = SkipSpace( s + 4 );
        int sign = 1, n = 0;
        if( *s == '+' || *s == '-' )
        {
            sign = (*s == '-') ? -1 : 1;
            s = SkipSpace( s + 1 );
            if( !isdigit( (unsigned char)*s ) )
                return "bad relative offset";
            while( isdigit( (unsigned char)*s ) )
                n = n * 10 + (*s++ - '0');
        }
        s = SkipSpace( s );
        if( *s != ']' )
            return "missing ]";
        s++;
        o.kind  = 'c';
        o.rel   = 1;
        o.index = sign * n;
    }
    else if( *s == 'v' || *s == 'r' || *s == 'c' || *s == 'a' || *s == 't' )
    {
        o.kind = *s++;
        int sign = 1, n = 0;
        if( *s == '-' && o.kind == 'c' )
        {
            sign = -1;
            s++;
        }
        if( !isdigit( (unsigned char)*s ) )
            return "register without a number";
        while( isdigit( (unsigned char)*s ) )
            n = n * 10 + (*s++ - '0');
        o.index = sign * n;
    }
    else
        return "unknown register";

modifiers:
    // which registers exist
    switch( o.kind )
    {
        case 'v': if( o.index > (pixel ? 1 : 15) )                  return "input register out of range"; break;
        case 'r': if( o.index > (pixel ? 1 : 11) )                  return "temporary register out of range"; break;
        case 'c':
            if( pixel ? (o.index < 0 || o.index > 15) : (!o.rel && (o.index < -96 || o.index > 95)) )
                return "constant out of range";
            break;
        case 'a': if( pixel || o.index != 0 )                       return "address register a0 only"; break;
        case 't': if( !pixel || o.index > 3 )                       return "texture register out of range"; break;
        case 'o': if( pixel )                                       return "output register in a pixel program"; break;
        case 'z': case 'p': case 's': if( !pixel )                  return "combiner register in a vertex program"; break;
        case 'q': if( !pixel )                                      return "vT register in a vertex program"; break;
    }

    // modifiers
    while( *s == '_' )
    {
        s++;
        if( StartsWith( s, "sat" ) )        { o.sat  = 1; s += 3; }
        else if( StartsWith( s, "bias" ) )  { o.bias = 1; s += 4; }
        else if( StartsWith( s, "bx2" ) )   { o.bx2  = 1; s += 3; }
        else return "unknown source modifier";
    }

    // swizzle or write mask
    int k = 0;
    if( *s == '.' )
    {
        s = SkipSpace( s + 1 );         // the Xbox assembler took "c-2. w" (VS0025)
        while( *s && k < 4 )
        {
            char c = SwizzleLetter( *s );
            if( !c )
                break;
            o.swz[k++] = c;
            s++;
        }
        if( !k )
            return "empty swizzle";
    }
    o.swz[k] = 0;
    s = SkipSpace( s );
    if( *s )
        return "unexpected text after operand";

    if( dest )
    {
        if( o.neg || o.invert || o.bias || o.bx2 || o.sat )
            return "modifier on a destination";
        if( o.kind == 'c' || o.kind == 'z' || o.kind == 'p' || o.kind == 's' || o.kind == 'q' || (o.kind == 'v' && !pixel) )
            return "register cannot be written";
        if( k == 4 && strcmp( o.swz, "xyzw" ) == 0 )
            o.swz[0] = 0;
    }
    else
    {
        if( o.kind == 'o' )
            return "output register read";
        if( !k )
            strcpy( o.swz, "xyzw" );
        else
            for( ; k < 4; k++ )
                o.swz[k] = o.swz[k - 1];
    }
    return NULL;
}

struct opinfo
{
    const char* name;
    int         nsrc;
    int         pixel;      // 0 vertex only, 1 pixel only, 2 both
};

const opinfo s_Ops[] =
{
    { "mov", 1, 2 }, { "add", 2, 2 }, { "sub", 2, 2 }, { "mul", 2, 2 }, { "mad", 3, 2 },
    { "dp3", 2, 2 }, { "dp4", 2, 2 },
    { "min", 2, 0 }, { "max", 2, 0 }, { "rcp", 1, 0 }, { "rsq", 1, 0 }, { "sge", 2, 0 }, { "slt", 2, 0 },
    { "lrp", 3, 1 }, { "cnd", 3, 1 }, { "xfc", 7, 1 }, { "tex", 0, 1 },
};

const opinfo* FindOp( const char* name )
{
    for( unsigned i = 0; i < sizeof(s_Ops) / sizeof(s_Ops[0]); i++ )
        if( strcmp( s_Ops[i].name, name ) == 0 )
            return &s_Ops[i];
    return NULL;
}

// One instruction (no "+"), trimmed and not empty.
bool ParseInstr( const char* text, program& p, int line, int coissue, char* err, int err_size )
{
    if( p.n >= MAX_INSTR )
    {
        Error( err, err_size, line, "more than %d instructions", MAX_INSTR );
        return false;
    }
    instr& in = p.ins[p.n];
    memset( &in, 0, sizeof(in) );
    in.line    = line;
    in.coissue = coissue;

    // opcode and result modifiers: mul_x2
    char word[32];
    int  k = 0;
    while( text[k] && !isspace( (unsigned char)text[k] ) && k < (int)sizeof(word) - 1 )
    {
        word[k] = text[k];
        k++;
    }
    word[k] = 0;
    const char* args = SkipSpace( text + k );

    char* mod = strchr( word, '_' );
    if( mod )
        *mod++ = 0;
    const opinfo* op = FindOp( word );
    if( !op || (op->pixel == 0 && p.pixel) || (op->pixel == 1 && !p.pixel) )
    {
        Error( err, err_size, line, "instruction \"%s\" is not translated (%s program)", text, p.pixel ? "pixel" : "vertex" );
        return false;
    }
    strcpy( in.op, word );
    while( mod && *mod )
    {
        char* next = strchr( mod, '_' );
        if( next )
            *next++ = 0;
        if( !p.pixel )                      { Error( err, err_size, line, "result modifier in a vertex program: %s", text ); return false; }
        if( strcmp( mod, "x2" ) == 0 )      in.x2  = 1;
        else if( strcmp( mod, "x4" ) == 0 ) in.x4  = 1;
        else if( strcmp( mod, "d2" ) == 0 ) in.d2  = 1;
        else if( strcmp( mod, "sat" ) == 0 ) in.sat = 1;
        else { Error( err, err_size, line, "unknown result modifier _%s", mod ); return false; }
        mod = next;
    }

    // operands
    int want = (strcmp( in.op, "xfc" ) == 0) ? 7 : 1 + op->nsrc;
    const char* s = args;
    while( *s )
    {
        const char* e = strchr( s, ',' );
        int len = e ? (int)(e - s) : (int)strlen( s );
        char one[64];
        if( len >= (int)sizeof(one) || in.nops >= MAX_OPS )
        {
            Error( err, err_size, line, "operand list too long: %s", text );
            return false;
        }
        memcpy( one, s, len );
        one[len] = 0;
        char t[64];
        Trim( t, one, sizeof(t) );
        int dest = (in.nops == 0 && strcmp( in.op, "xfc" ) != 0);
        const char* why = ParseOperand( t, p.pixel, dest, in.o[in.nops] );
        if( why )
        {
            Error( err, err_size, line, "%s: \"%s\" in \"%s\"", why, t, text );
            return false;
        }
        in.nops++;
        s = e ? e + 1 : s + len;
    }
    if( in.nops != want )
    {
        Error( err, err_size, line, "%d operands, expected %d: %s", in.nops, want, text );
        return false;
    }
    if( strcmp( in.op, "tex" ) == 0 && in.o[0].kind != 't' )
    {
        Error( err, err_size, line, "tex writes a t register: %s", text );
        return false;
    }

    // The register combiners can select blue in the alpha half only; in a colour
    // half the same selector bit means RGB (NV_register_combiners, componentUsage).
    // So ".b" gives a colour result the whole colour. Alpha-only results keep
    // their text: the shader cache is keyed on it.
    if( p.pixel && strcmp( in.op, "xfc" ) != 0 && strcmp( in.o[0].swz, "w" ) != 0 )
        for( int i = 1; i < in.nops; i++ )
            if( strcmp( in.o[i].swz, "zzzz" ) == 0 )
                strcpy( in.o[i].swz, "xyzz" );

    // what is read
    for( int i = 0; i < in.nops; i++ )
    {
        const operand& o = in.o[i];
        if( o.kind == 'v' && !p.pixel && o.index < 4 )
            p.v_used[o.index] = 1;
        if( o.kind == 'c' )
        {
            if( o.rel )
                p.rel = 1;
            else
                p.c_used[o.index + 96] = 1;
        }
        if( o.kind == 'p' ) p.prod = 1;
        if( o.kind == 's' ) p.sum  = 1;
    }
    if( strcmp( in.op, "tex" ) == 0 )
        p.t_sampled[in.o[0].index] = 1;
    if( strcmp( in.op, "xfc" ) == 0 )
        p.xfc = 1;
    p.n++;
    return true;
}

bool Parse( const char* src, program& p, char* err, int err_size )
{
    int line = 0, pending = 0;
    while( *src )
    {
        const char* e = strchr( src, '\n' );
        int len = e ? (int)(e - src) : (int)strlen( src );
        line++;
        char raw[LINE_LEN];
        if( len >= LINE_LEN )
        {
            Error( err, err_size, line, "line longer than %d characters", LINE_LEN - 1 );
            return false;
        }
        memcpy( raw, src, len );
        raw[len] = 0;
        src = e ? e + 1 : src + len;

        // comments: ; and //
        char* c = strchr( raw, ';' );
        if( c ) *c = 0;
        c = strstr( raw, "//" );
        if( c ) *c = 0;
        char t[LINE_LEN];
        Trim( t, raw, sizeof(t) );
        if( !t[0] || StartsWith( t, "xvs." ) || StartsWith( t, "xps." ) )
            continue;

        if( !p.pixel )
        {
            if( !ParseInstr( t, p, line, 0, err, err_size ) )
                return false;
            continue;
        }

        // pixel: "a + b" pairs, and a trailing "+" pairs with the next line
        char* part = t;
        int   first = 1;
        while( part )
        {
            char* plus = strchr( part, '+' );
            if( plus )
                *plus = 0;
            char one[LINE_LEN];
            Trim( one, part, sizeof(one) );
            if( one[0] )
            {
                if( !ParseInstr( one, p, line, pending || !first, err, err_size ) )
                    return false;
                pending = 0;
                first   = 0;
            }
            if( plus && !*SkipSpace( plus + 1 ) )
                pending = 1;            // line ends with "+"
            part = plus ? plus + 1 : NULL;
        }
    }
    return true;
}

//------------------------------------------------------------------------------
//  Writing Cg
//------------------------------------------------------------------------------

const char* const s_OutName[] = { "oPos", "oD0", "oD1", "oT0", "oT1", "oT2", "oT3" };

void SourceExpr( const program& p, const operand& o, char* buf, int size )
{
    char base[48];
    switch( o.kind )
    {
        case 'c':
            if( o.rel )                             snprintf( base, sizeof(base), "c_rel[a0 + %d]", o.index );
            else if( p.pixel )                      snprintf( base, sizeof(base), "c%d", o.index );
            else if( o.index < 0 )                  snprintf( base, sizeof(base), "c_m%d", -o.index );
            else if( p.rel )                        snprintf( base, sizeof(base), "c_rel[%d]", o.index );
            else                                    snprintf( base, sizeof(base), "c%d", o.index );
            break;
        case 'z': strcpy( base, "float4(0.0)" ); break;
        case 'v':
            // Both Xbox vertex declarations stop at v3 (shader_mgr.inl s_dwRigidDesc,
            // s_dwSkinDesc). VS0025 reads v9, which no stream feeds: an unfed input
            // register reads (0,0,0,1). No shipped combination uses VS0025.
            if( !p.pixel && o.index > 3 ) { strcpy( base, "float4(0.0, 0.0, 0.0, 1.0)" ); break; }
            snprintf( base, sizeof(base), "v%d", o.index );
            break;
        case 'p': strcpy( base, "fc_prod" ); break;
        case 'q': snprintf( base, sizeof(base), "vT%d", o.index ); break;  // declared when tN is sampled
        case 's': strcpy( base, "fc_sum" ); break;
        default:  snprintf( base, sizeof(base), "%c%d", o.kind, o.index ); break;
    }
    char e[256];
    if( strcmp( o.swz, "xyzw" ) == 0 || o.kind == 'z' )
        snprintf( e, sizeof(e), "%s", base );
    else
        snprintf( e, sizeof(e), "%s.%s", base, o.swz );

    char t[300];
    if( o.sat )    { snprintf( t, sizeof(t), "saturate(%s)", e );       strcpy( e, t ); }
    if( o.bias )   { snprintf( t, sizeof(t), "(%s - 0.5)", e );         strcpy( e, t ); }
    if( o.bx2 )    { snprintf( t, sizeof(t), "(2.0 * %s - 1.0)", e );   strcpy( e, t ); }
    if( o.invert ) { snprintf( t, sizeof(t), "(1.0 - %s)", e );         strcpy( e, t ); }
    if( o.neg )    { snprintf( t, sizeof(t), "(-%s)", e );              strcpy( e, t ); }
    snprintf( buf, size, "%s", e );
}

// The value of an arithmetic instruction as a float4 expression.
void ResultExpr( const program& p, const instr& in, char* buf, int size )
{
    char a[300] = "", b[300] = "", c[300] = "";
    if( in.nops > 1 ) SourceExpr( p, in.o[1], a, sizeof(a) );
    if( in.nops > 2 ) SourceExpr( p, in.o[2], b, sizeof(b) );
    if( in.nops > 3 ) SourceExpr( p, in.o[3], c, sizeof(c) );
    const char* op = in.op;
    if(      !strcmp( op, "mov" ) ) snprintf( buf, size, "%s", a );
    else if( !strcmp( op, "add" ) ) snprintf( buf, size, "(%s + %s)", a, b );
    else if( !strcmp( op, "sub" ) ) snprintf( buf, size, "(%s - %s)", a, b );
    else if( !strcmp( op, "mul" ) ) snprintf( buf, size, "(%s * %s)", a, b );
    else if( !strcmp( op, "mad" ) ) snprintf( buf, size, "(%s * %s + %s)", a, b, c );
    else if( !strcmp( op, "dp3" ) ) snprintf( buf, size, "float4(dot((%s).xyz, (%s).xyz))", a, b );
    else if( !strcmp( op, "dp4" ) ) snprintf( buf, size, "float4(dot(%s, %s))", a, b );
    else if( !strcmp( op, "min" ) ) snprintf( buf, size, "min(%s, %s)", a, b );
    else if( !strcmp( op, "max" ) ) snprintf( buf, size, "max(%s, %s)", a, b );
    else if( !strcmp( op, "rcp" ) ) snprintf( buf, size, "float4(1.0 / (%s).x)", a );
    else if( !strcmp( op, "rsq" ) ) snprintf( buf, size, "float4(rsqrt(abs((%s).x)))", a );
    else if( !strcmp( op, "sge" ) ) snprintf( buf, size, "step(%s, %s)", b, a );
    else if( !strcmp( op, "slt" ) ) snprintf( buf, size, "(1.0 - step(%s, %s))", b, a );
    else if( !strcmp( op, "lrp" ) ) snprintf( buf, size, "lerp(%s, %s, %s)", c, b, a );
    else if( !strcmp( op, "cnd" ) ) snprintf( buf, size, "(((%s).w > 0.5) ? %s : %s)", a, b, c );
    else                            snprintf( buf, size, "float4(0.0)" );
}

// NV2A register combiners compute in [-1,1]: a result outside that range is
// clamped before it is written. expr is the instruction's value after its
// _x2/_x4/_d2 scale. Writes the Cg expression for the value actually stored.
//
// Decided 2026-12-21: faithful, at the least cost. _sat is saturate(), free on
// the SGX. The [-1,1] clamp is left out only where the value cannot leave that
// range: mov, mul and cnd, unscaled, of registers that are already in range
// (t, v, r and zero; no _bias or 1- source, which can leave it). Constants are
// set by the CPU and may be larger, so reading one keeps the clamp.
void CombinerResult( const instr& in, const char* expr, char* buf, int size )
{
    if( in.sat )
    {
        snprintf( buf, size, "saturate(%s)", expr );
        return;
    }
    int in_range = !in.x2 && !in.x4 &&
                   (!strcmp( in.op, "mov" ) || !strcmp( in.op, "mul" ) || !strcmp( in.op, "cnd" ));
    for( int i = 1; i < in.nops && in_range; i++ )
    {
        const operand& o = in.o[i];
        if( o.kind == 'c' || o.bias || o.invert )
            in_range = 0;
    }
    if( in_range )
        snprintf( buf, size, "%s", expr );
    else
        snprintf( buf, size, "clamp(%s, -1.0, 1.0)", expr );
}

void WriteBody( writer& w, const program& p, const xsh_cg_options& opt )
{
    int k = 0;      // temporaries for paired instructions
    for( int i = 0; i < p.n; )
    {
        // a group: one instruction and any paired with it
        int j = i + 1;
        while( j < p.n && p.ins[j].coissue )
            j++;

        for( int g = i; g < j; g++ )
        {
            const instr& in = p.ins[g];
            if( !strcmp( in.op, "tex" ) )
            {
                int s = in.o[0].index;
                if( opt.cube_stages & (1u << s) )
                    Write( w, "    t%d = texCUBE(s%d, vT%d.xyz);\n", s, s, s );
                else
                    Write( w, "    t%d = tex2Dproj(s%d, vT%d.xyw);\n", s, s, s );
                if( opt.kill_stages & (1u << s) )
                    Write( w, "    if( t%d.w <= 0.0 ) discard;\n", s );
                continue;
            }
            if( !strcmp( in.op, "xfc" ) )
            {
                // every input clamped to [0,1] first, then inverted if "1-"
                operand o[7];
                char    e[7][300];
                for( int n = 0; n < 7; n++ )
                {
                    o[n] = in.o[n];
                    o[n].sat = 1;
                }
                // prod and sum exist before A..D read them. Masks with both
                // xfc_Fog and xfc_Std stitch two xfc lines (9 shipped pixel
                // shaders); each is written in turn and the last one gives
                // the colour, as sequential assembly does.
                SourceExpr( p, o[4], e[4], sizeof(e[4]) );
                SourceExpr( p, o[5], e[5], sizeof(e[5]) );
                Write( w, "    fc_prod = %s * %s;\n", e[4], e[5] );
                Write( w, "    fc_sum = r0 + v1;\n" );
                for( int n = 0; n < 4; n++ )
                    SourceExpr( p, o[n], e[n], sizeof(e[n]) );
                SourceExpr( p, o[6], e[6], sizeof(e[6]) );
                Write( w, "    fc = float4((%s).xyz * (%s).xyz + (1.0 - (%s).xyz) * (%s).xyz + (%s).xyz, (%s).w);\n",
                       e[0], e[1], e[0], e[2], e[3], e[6] );
                continue;
            }
            char r[1024];
            ResultExpr( p, in, r, sizeof(r) );
            if( in.x2 || in.x4 || in.d2 )
            {
                char t[1100];
                snprintf( t, sizeof(t), "(%s * %s)", r, in.x4 ? "4.0" : in.x2 ? "2.0" : "0.5" );
                strcpy( r, t );
            }
            if( p.pixel )
            {
                char t[1200];
                CombinerResult( in, r, t, sizeof(t) );
                strcpy( r, t );
            }
            Write( w, "    float4 k%d = %s;\n", k + (g - i), r );
        }
        for( int g = i; g < j; g++ )
        {
            const instr& in = p.ins[g];
            if( !strcmp( in.op, "tex" ) || !strcmp( in.op, "xfc" ) )
                continue;
            const operand& d = in.o[0];
            int t = k + (g - i);
            if( d.kind == 'a' )
                Write( w, "    a0 = (int)floor(k%d.x + 0.5);\n", t );
            else
            {
                char name[8];
                if( d.kind == 'o' ) snprintf( name, sizeof(name), "%s", s_OutName[d.index] );
                else                snprintf( name, sizeof(name), "%c%d", d.kind, d.index );
                if( d.swz[0] ) Write( w, "    %s.%s = k%d.%s;\n", name, d.swz, t, d.swz );
                else           Write( w, "    %s = k%d;\n", name, t );
            }
        }
        k += j - i;
        i  = j;
    }
}

} // namespace

int xsh_to_cg( const char* src, int pixel, const xsh_cg_options* popt,
               char* out, int out_size, char* err, int err_size )
{
    static program p;           // 512 instructions: too big for a thread stack
    memset( &p, 0, sizeof(p) );
    p.pixel = pixel;
    xsh_cg_options opt;
    memset( &opt, 0, sizeof(opt) );
    if( popt )
        opt = *popt;
    if( err && err_size > 0 )
        err[0] = 0;

    if( !Parse( src, p, err, err_size ) )
        return -1;

    writer w = { out, out_size, 0 };
    Write( w, "// Translated from Xbox %s assembly by Support/Render/vita_xsh_cg.cpp\n", pixel ? "pixel" : "vertex" );

    // constants
    for( int i = 0; i < 192; i++ )
    {
        if( !p.c_used[i] )
            continue;
        int n = i - 96;
        if( pixel )         Write( w, "uniform float4 c%d;\n", n );
        else if( n < 0 )    Write( w, "uniform float4 c_m%d;\n", -n );
        else if( !p.rel )   Write( w, "uniform float4 c%d;\n", n );
    }
    if( p.rel )
        Write( w, "uniform float4 c_rel[96];\n" );

    if( !pixel )
    {
        Write( w, "\nvoid main(\n" );
        for( int i = 0; i < 4; i++ )
            if( p.v_used[i] )
            {
                int n = opt.v_size[i];
                if( n < 1 || n > 4 ) n = 4;
                if( n == 1 ) Write( w, "    float in_v%d,\n", i );
                else         Write( w, "    float%d in_v%d,\n", n, i );
            }
        Write( w, "    out float4 xPos : POSITION, out float4 xD0 : COLOR0, out float4 xD1 : COLOR1,\n"
                  "    out float4 xT0 : TEXCOORD0, out float4 xT1 : TEXCOORD1, out float4 xT2 : TEXCOORD2, out float4 xT3 : TEXCOORD3%s )\n"
                  "{\n", opt.point_lights ? ",\n    out float3 xPosL : TEXCOORD4" : "" );
        for( int i = 0; i < 4; i++ )
            if( p.v_used[i] )
            {
                // Direct3D fills missing components with (x, 0, 0, 1)
                static const char* const fill[5] = { "", "in_v%d, 0, 0, 1", "in_v%d, 0, 1", "in_v%d, 1", "in_v%d" };
                int n = opt.v_size[i];
                if( n < 1 || n > 4 ) n = 4;
                char init[64];
                snprintf( init, sizeof(init), fill[n], i );
                Write( w, "    float4 v%d = float4(%s)%s;\n", i, init, (i == 3 && opt.bgra_v3) ? ".zyxw" : "" );
            }
        Write( w, "    float4 r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0, r6 = 0, r7 = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0;\n"
                  "    int a0 = 0;\n"
                  "    float4 oPos = 0, oD0 = 0, oD1 = 0;\n"
                  "    float4 oT0 = float4(0, 0, 0, 1), oT1 = float4(0, 0, 0, 1), oT2 = float4(0, 0, 0, 1), oT3 = float4(0, 0, 0, 1);\n\n" );
        WriteBody( w, p, opt );
        Write( w, "\n    xPos = oPos;\n"
                  "    xD0  = saturate(oD0);\n"
                  "    xD1  = saturate(oD1);\n"
                  "    xT0  = oT0;\n"
                  "    xT1  = oT1;\n"
                  "    xT2  = oT2;\n"
                  "    xT3  = oT3;\n" );
        if( opt.point_lights )
            Write( w, "    xPosL = in_v0.xyz;\n" );
        Write( w, "}\n" );
    }
    else
    {
        for( int i = 0; i < 4; i++ )
            if( p.t_sampled[i] )
                Write( w, "uniform %s s%d : TEXUNIT%d;\n", (opt.cube_stages & (1u << i)) ? "samplerCUBE" : "sampler2D", i, i );
        if( opt.const_alpha )
            Write( w, "uniform float4 xBlendConst;\n" );
        if( opt.point_lights )
            for( int i = 16; i < 22; i++ )
                if( opt.point_lights > 1 || i == 16 || i == 19 )
                    Write( w, "uniform float4 c%d;\n", i );
        Write( w, "\nfloat4 main( float4 vD0 : COLOR0, float4 vD1 : COLOR1" );
        for( int i = 0; i < 4; i++ )
            if( p.t_sampled[i] )
                Write( w, ", float4 vT%d : TEXCOORD%d", i, i );
        if( opt.point_lights )
            Write( w, ", float3 vPosL : TEXCOORD4" );
        Write( w, " ) : COLOR\n"
                  "{\n"
                  "    float4 v0 = vD0, v1 = vD1;\n"
                  "    float4 r0 = 0, r1 = 0;\n"
                  "    float4 t0 = 0, t1 = 0, t2 = 0, t3 = 0;\n"
                  "    float4 fc = 0, fc_prod = 0, fc_sum = 0;\n\n" );
        if( opt.point_lights == 1 )
            Write( w, "    v0.xyz = saturate(v0.xyz + c19.xyz * saturate(1.0 - distance(vPosL, c16.xyz) * c16.w));\n" );
        else if( opt.point_lights )
            Write( w, "    v0.xyz = saturate(v0.xyz + c19.xyz * saturate(1.0 - distance(vPosL, c16.xyz) * c16.w)\n"
                      "                             + c20.xyz * saturate(1.0 - distance(vPosL, c17.xyz) * c17.w)\n"
                      "                             + c21.xyz * saturate(1.0 - distance(vPosL, c18.xyz) * c18.w));\n" );
        WriteBody( w, p, opt );
        Write( w, "\n    float4 xOut = saturate(%s);\n", p.xfc ? "fc" : "r0" );
        if( opt.alpha_test )
            Write( w, "    if( xOut.w * 255.0 <= 4.0 ) discard;\n" );
        if( opt.const_alpha )
            Write( w, "    xOut.w = xBlendConst.w;\n" );
        Write( w, "    return xOut;\n" );
        Write( w, "}\n" );
    }

    if( w.overflow )
    {
        Error( err, err_size, 0, "program longer than the %d-byte output buffer", out_size );
        return -1;
    }
    return out_size - w.left;
}
