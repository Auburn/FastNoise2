#pragma once
#include "Utils.inl"

namespace FastNoise
{
    // GetGradientDotPerlin() is the dot product of an offset and a gradient, the top bits of a hash from HashPrimesHB() pick the gradient

    // The value, negated if a bit of the index is set. The index is a hash shifted down once for all its uses: clang merges the shifts and
    // the multiply of a hash into another multiply if a sign bit is shifted up from the hash itself
    template<typename F, typename I>
    FS_FORCEINLINE static F FlipSign( F value, I index, int bit )
    {
        return value ^ FS::Cast<float>( ( index << ( 31 - bit ) ) & I( 1 << 31 ) );
    }

    // Functor because MSVC stops inlining FS_BIND_INTRINSIC lambdas in functions as large as Perlin 4D
    struct PermuteTwoTables
    {
        template<typename T, typename INDEX>
        FS_FORCEINLINE T operator()( T low, INDEX index, T high ) const
        {
            return _mm512_permutex2var_ps( low, index, high );
        }
    };

    // AArch64 tables of gradient components that are 0 or +-1. They hold the top byte of twice the component, the other bytes of 0.0f and
    // +-2.0f are 0
    template<typename... T>
    static constexpr std::array<std::uint8_t, sizeof...( T )> DoubledComponents( T... component )
    {
        return { (std::uint8_t)( component == 0 ? 0 : component > 0 ? 0x40 : 0xC0 )... };
    }

    // table[index % N], as float
    template<typename F, typename I, size_t N>
    FS_FORCEINLINE static F LookUpDoubled( const std::array<std::uint8_t, N>& table, I index )
    {
        return FS::Cast<float>( LookUpBytes<N>( table.data(), ( ( index & I( N - 1 ) ) << 24 ) | I( 0x00FFFFFF ) ) );
    }

    template<typename F, typename I>
    FS_FORCEINLINE static F GetGradientDotPerlin( I hash, F fX, F fY, F fZ )
    {
        hash >>= 32 - 4;

        if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F )
        {
            F gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hash, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 0, -1, 0 ) );
            F gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hash, FS::Constant<float>( 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 ) );
            F gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hash, FS::Constant<float>( 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 1, 0, -1 ) );

            return FS::FMulAdd( gX, fX, FS::FMulAdd( fY, gY, fZ * gZ ));
        }
        else if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AARCH64 )
        {
            static constexpr auto kX = DoubledComponents( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 0, -1, 0 );
            static constexpr auto kY = DoubledComponents( 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 );
            static constexpr auto kZ = DoubledComponents( 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 1, 0, -1 );
            F gX = LookUpDoubled<F>( kX, hash );
            F gY = LookUpDoubled<F>( kY, hash );
            F gZ = LookUpDoubled<F>( kZ, hash );

            return Fused::FMulAdd( gX, fX, Fused::FMulAdd( fY, gY, fZ * gZ ) ) * F( 0.5f );
        }
        else
        {
            I hasha13 = hash & I( 13 );

            // if h > 7 then y, else x
            typename F::MaskType gt7;
            if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::SSE41 )
            {
                gt7 = FS::Cast<FS::Mask<32>>( hash << 28 );
            }
            else
            {
                gt7 = hasha13 > I( 7 );
            }
            F u = FS::Select( gt7, fY, fX );

            // if h < 4 then y else if h is 12 or 14 then x else z
            F v = FS::Select( hasha13 == I( 12 ), fX, fZ );
            v = FS::Select( hasha13 < I( 2 ), fY, v );

            if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX2 )
            {
                // Look up the sign bits as +/-1 and apply them with mul/FMA
                F h1 = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar_ps ), FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1 ), hash );
                F h2 = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar_ps ), FS::Constant<float>( 1, 1, -1, -1, 1, 1, -1, -1 ), hash );

                return FS::FMulAdd( v, h2, u * h1 );
            }
            else
            {
                return FlipSign( u, hash, 0 ) + FlipSign( v, hash, 1 );
            }
        }
    }

    template<typename F, typename I>
    FS_FORCEINLINE static F GetGradientDotPerlin( I hash, F fX, F fY )
    {
        // ( 1+R2, 1 ) ( -1-R2, 1 ) ( 1+R2, -1 ) ( -1-R2, -1 )
        // ( 1, 1+R2 ) ( 1, -1-R2 ) ( -1, 1+R2 ) ( -1, -1-R2 )
        hash >>= 32 - 3;

        if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F )
        {
            F gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hash, FS::Constant<float>( 1 + kRoot2f, -1 - kRoot2f, 1 + kRoot2f, -1 - kRoot2f, 1, -1, 1, -1, 1 + kRoot2f, -1 - kRoot2f, 1 + kRoot2f, -1 - kRoot2f, 1, -1, 1, -1 ) );
            F gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hash, FS::Constant<float>( 1, 1, -1, -1, 1 + kRoot2f, 1 + kRoot2f, -1 - kRoot2f, -1 - kRoot2f, 1, 1, -1, -1, 1 + kRoot2f, 1 + kRoot2f, -1 - kRoot2f, -1 - kRoot2f ) );

            return FS::FMulAdd( gX, fX, fY * gY );
        }
        else if constexpr( F::FeatureFlags & ( FastSIMD::FeatureFlag::AVX2 | FastSIMD::FeatureFlag::AARCH64 ) )
        {
            static constexpr float kX[] = { 1 + kRoot2f, -1 - kRoot2f, 1 + kRoot2f, -1 - kRoot2f, 1, -1, 1, -1 };
            static constexpr float kY[] = { 1, 1, -1, -1, 1 + kRoot2f, 1 + kRoot2f, -1 - kRoot2f, -1 - kRoot2f };
            F gX = LookUp<F>( kX, hash );
            F gY = LookUp<F>( kY, hash );

            return Fused::FMulAdd( gX, fX, fY * gY );
        }
        else
        {
            fX = FlipSign( fX, hash, 0 );
            fY = FlipSign( fY, hash, 1 );

            F u = FS::SelectHighBit( hash << 29, fY, fX );
            F v = FS::SelectHighBit( hash << 29, fX, fY );

            return FS::FMulAdd( F( 1.0f + kRoot2f ), u, v );
        }
    }

    // Every form adds up x + ( y + ( z + w ) ), so it rounds the same as GetGradientDotPerlin( hash, 1, 0, 0, 0 ) * fX + GetGradientDotPerlin( hash, 0, fY, fZ, fW )
    template<typename F, typename I>
    FS_FORCEINLINE static F GetGradientDotPerlin( I hash, F fX, F fY, F fZ, F fW )
    {
        hash >>= 32 - 5;

        if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F )
        {
            F gX = FS::NativeExec<F>( PermuteTwoTables{}, FS::Constant<float>( 0, 0, 0, 0, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 ), hash, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1 ) );
            F gY = FS::NativeExec<F>( PermuteTwoTables{}, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0 ), hash, FS::Constant<float>( 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1 ) );

            // gZ and gW don't depend on hash bit 0, so they only need single table permutes
            I hashShifted = hash >> 1;
            F gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hashShifted, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 1, -1, -1 ) );
            F gW = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), hashShifted, FS::Constant<float>( 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1, 0, 0, 0, 0 ) );

            return FS::FMulAdd( gX, fX, FS::FMulAdd( fY, gY, FS::FMulAdd( fZ, gZ, fW * gW ) ));
        }
        else if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AARCH64 )
        {
            static constexpr auto kX = DoubledComponents( 0, 0, 0, 0, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1 );
            static constexpr auto kY = DoubledComponents( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1 );
            static constexpr auto kZ = DoubledComponents( 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1, 1, 1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, -1, -1, -1, -1 );
            static constexpr auto kW = DoubledComponents( 1, 1, 1, 1, -1, -1, -1, -1, 1, 1, 1, 1, -1, -1, -1, -1, 1, 1, 1, 1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0 );
            F gX = LookUpDoubled<F>( kX, hash );
            F gY = LookUpDoubled<F>( kY, hash );
            F gZ = LookUpDoubled<F>( kZ, hash );
            F gW = LookUpDoubled<F>( kW, hash );

            return Fused::FMulAdd( gX, fX, Fused::FMulAdd( fY, gY, Fused::FMulAdd( fZ, gZ, fW * gW ) ) ) * F( 0.5f );
        }
        else
        {
            I p = hash & I( 3 << 3 );

            F a = FS::Select( p > I( 0 ), fX, fY );
            F b = FS::SelectHighBit( hash << 27, fY, fZ );
            F c = FS::Select( p > I( 2 << 3 ), fZ, fW );

            if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX2 )
            {
                // Look up the sign bits as +/-1 and apply them with mul/FMA
                F aSign = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar_ps ), FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1 ), hash );
                F bSign = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar_ps ), FS::Constant<float>( 1, 1, -1, -1, 1, 1, -1, -1 ), hash );
                F cSign = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar8x32_ps ), FS::Constant<float>( 1, 1, 1, 1, -1, -1, -1, -1 ), hash );

                return FS::FMulAdd( a, aSign, FS::FMulAdd( b, bSign, c * cSign ) );
            }
            else
            {
                return FlipSign( a, hash, 0 ) + ( FlipSign( b, hash, 1 ) + FlipSign( c, hash, 2 ) );
            }
        }
    }
}
