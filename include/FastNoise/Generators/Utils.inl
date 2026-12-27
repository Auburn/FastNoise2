#pragma once
#include <array>
#include <climits>

namespace FastNoise
{
    namespace Primes
    {
        static constexpr int X = (int)0xF797C5C7;
        static constexpr int Y = (int)0x6C060C89;
        static constexpr int Z = (int)0x465FD04F;
        static constexpr int W = (int)0xF7A62279;

        static constexpr int Lookup[] = { X,Y,Z,W };
    }

    namespace HashMultiplier
    {
        static constexpr int A = (int)0xB7E0A5F5;
    };

    static constexpr double kRoot2 = 1.4142135623730950488016887242097;
    static constexpr double kRoot3 = 1.7320508075688772935274463415059;
    static constexpr double kRoot5 = 2.2360679774997896964091736687313;
    static constexpr double kSkew2 = 1.0 / ( kRoot3 + 1.0 );
    static constexpr double kSkew4 = 1.0 / ( kRoot5 + 1.0 );

    static constexpr float kValueBounds = 2147483648.f;
    static constexpr float kRoot2f = kRoot2;
    static constexpr float kRoot3f = kRoot3;
    static constexpr float kSkew2f = kSkew2;
    static constexpr float kSkew4f = kSkew4;

    // Equivalent to FS::Convert<int32_t>( floored ), on AVX512 the conversion rounds down directly so it doesn't have to wait on the floor
    template<typename F>
    FS_FORCEINLINE static auto FloorToInt( F value, F floored )
    {
        using I = decltype( FS::Convert<std::int32_t>( floored ) );

        if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F )
        {
            return FS::NativeExec<I>( []( auto a ) { return _mm512_cvt_roundps_epi32( a, 0x09 ); }, value ); // _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC
        }
        else
        {
            return FS::Convert<std::int32_t>( floored );
        }
    }

    // The hash and interpolation helpers are templated on the register type so they also work on the native
    // halves of float32v (.v0/.v1), for generators that evaluate each half separately to reduce register pressure

    template<typename I>
    FS_FORCEINLINE static I HashPrimes( I key )
    {
        key *= I( HashMultiplier::A );

        return ( key >> 15 ) ^ key;
    }

    template<typename I, typename... P>
    FS_FORCEINLINE static I HashPrimes( I seed, P... primedPos )
    {
        return HashPrimes( seed ^ ( primedPos ^ ... ) );
    }

    template<typename I, typename... P>
    FS_FORCEINLINE static I HashPrimesHB( I seed, P... primedPos )
    {
        I hash = seed;
        hash ^= ( primedPos ^ ... );

        hash *= I( HashMultiplier::A );
        return hash;
    }

    template<typename I, typename... P>
    FS_FORCEINLINE static auto GetValueCoord( I seed, P... primedPos )
    {
        I hash = seed;
        hash ^= (primedPos ^ ...);

        if constexpr( ( I::FeatureFlags & FastSIMD::FeatureFlag::x86 ) && !( I::FeatureFlags & FastSIMD::FeatureFlag::SSE41 ) )
        {
            // SSE2 has no 32 bit multiply, each one is emulated with pmuludq on the even and odd lanes plus a repack.
            // pmuludq only reads the low half of each 64 bit lane, so both multiplies can run before a single repack
            hash = FS::NativeExec<I>( []( auto h, auto a )
            {
                auto hOdd = _mm_srli_epi64( h, 32 );
                auto even = _mm_mul_epu32( _mm_mul_epu32( h, h ), a );
                auto odd = _mm_mul_epu32( _mm_mul_epu32( hOdd, hOdd ), a );

                // [ e0, e2, o1, o3 ] -> [ e0, o1, e2, o3 ]
                return _mm_shuffle_epi32( _mm_castps_si128( _mm_shuffle_ps( _mm_castsi128_ps( even ), _mm_castsi128_ps( odd ), 0x88 ) ), 0xD8 );
            }, hash, I( HashMultiplier::A ) );
        }
        else
        {
            hash *= hash * I( HashMultiplier::A );
        }
        return FS::Convert<float>( hash );
    }

    template<typename F>
    FS_FORCEINLINE static F Lerp( F a, F b, F t )
    {
        return FS::FMulAdd( t, b - a, a );
    }

    template<typename F>
    FS_FORCEINLINE static F InterpHermite( F t )
    {
        return t * t * FS::FNMulAdd( t, F( 2 ), F( 3 ) );
    }

    template<typename F>
    FS_FORCEINLINE static F InterpQuintic( F t )
    {
        return t * t * t * FS::FMulAdd( t, FS::FMulAdd( t, F( 6 ), F( -15 ) ), F( 10 ) );
    }

    // x + y + z of scaled positions for the 3D skew. MSVC 19.5x (VS 2026) /fp:fast miscompiles k * ( x * f + y * f + z * f ) on
    // 2x wide registers: it factors f out of the sum but leaves it on z. Summing y + z first avoids it
    template<typename F>
    FS_FORCEINLINE static F SkewSum( F x, F y, F z )
    {
#if defined( _MSC_VER ) && !defined( __clang__ ) && _MSC_VER >= 1950
        return x + ( y + z );
#else
        return x + y + z;
#endif
    }

    FS_FORCEINLINE static float32v FastLengthSqrt( float32v sqrDist )
    {
        if constexpr( FastSIMD::IsRelaxed() )
        {
            float32v invSqrt = FS::InvSqrt( sqrDist );

            return FS::Masked( sqrDist != float32v( 0 ), sqrDist * invSqrt );
        }
        else
        {
            return FS::Sqrt( sqrDist );
        }
    }
}
