#include "DomainWarpSimplex.h"
#include "SimplexLattice.inl"

// The 4D vector contributions stay calls: inlined for every vertex they are up to 25% slower on SSE4.1 (clang) and take MSVC 8 times as
// long to compile. Except on GCC, which passes float32v arguments through memory
#if defined( __GNUC__ ) && !defined( __clang__ )
#define FN_WARP_HELPER_4D FS_FORCEINLINE static void
#else
#define FN_WARP_HELPER_4D static void FS_VECTORCALL
#endif

namespace FastNoise
{
    template<FastSIMD::FeatureSet SIMD = FastSIMD::FeatureSetDefault()>
    FS_FORCEINLINE static void ApplyGradientOuterProductVectorProductSimplex( int32v hash31, float32v fX, float32v fY, float32v multiplier, float32v& valueX, float32v& valueY )
    {
        int32v hashShifted = FS::BitShiftRightZeroExtend( hash31, 1 );
        int32v indexGradient = hashShifted * int32v( 12 >> 2 ); // [0,12) in the upper four bits
        int32v indexOuterVector = ( hashShifted * int32v( 0xAAAAAAAB ) ) & int32v( 0xC0000003 ); // [0,12) in bits 0,1,30,31 // ( -4LL << 30 ) / 3 )

        if constexpr( SIMD & FastSIMD::FeatureFlag::AVX512_F )
        {
            indexGradient >>= 28;
            indexOuterVector |= indexOuterVector >> 28;

            float32v gX = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexGradient, FS::Constant<float>( kRoot3f, -kRoot3f, 1, -1, kRoot3f, -kRoot3f, -1, 1, 2, -2, 0, 0, 0, 0, 0, 0 ) );
            float32v gY = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexGradient, FS::Constant<float>( 1, -1, kRoot3f, -kRoot3f, -1, 1, kRoot3f, -kRoot3f, 0, 0, 2, -2, 0, 0, 0, 0 ) );

            multiplier *= FS::FMulAdd( fY, gY, fX * gX );

            valueX = FS::FMulAdd( multiplier, FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexOuterVector, FS::Constant<float>( kRoot3f, -kRoot3f, 1, -1, kRoot3f, -kRoot3f, -1, 1, 2, -2, 0, 0, 0, 0, 0, 0 ) ), valueX );
            valueY = FS::FMulAdd( multiplier, FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexOuterVector, FS::Constant<float>( 1, -1, kRoot3f, -kRoot3f, -1, 1, kRoot3f, -kRoot3f, 0, 0, 2, -2, 0, 0, 0, 0 ) ), valueY );
        }
        else if constexpr( SIMD & ( FastSIMD::FeatureFlag::AVX2 | FastSIMD::FeatureFlag::AARCH64 ) ) // 8 entry tables
        {
            float32v finalSign = FS::Cast<float>( ( ( indexGradient >> 28 ) ^ indexOuterVector ) << 31 );
            indexGradient >>= 29;
            indexOuterVector = ( indexOuterVector >> 1 ) | ( indexOuterVector >> 29 );

            static constexpr float kX[] = { kRoot3f, 1, kRoot3f, -1, 2, 0, 0, 0 };
            static constexpr float kY[] = { 1, kRoot3f, -1, kRoot3f, 0, 2, 0, 0 };
            float32v gX = LookUp<float32v>( kX, indexGradient );
            float32v gY = LookUp<float32v>( kY, indexGradient );

            multiplier *= Fused::FMulAdd( fY, gY, fX * gX ) ^ finalSign;

            valueX = Fused::FMulAdd( multiplier, LookUp<float32v>( kX, indexOuterVector ), valueX );
            valueY = Fused::FMulAdd( multiplier, LookUp<float32v>( kY, indexOuterVector ), valueY );
        }
        else
        {
            {
                float32v u = FS::SelectHighBit( indexGradient << 2, fY, fX );
                float32v v = FS::SelectHighBit( indexGradient << 2, fX, fY );

                float32v a = u * FS::SelectHighBit( indexGradient, float32v( 2 ), float32v( kRoot3f ) );
                float32v b = v ^ FS::Cast<float>( ( indexGradient >> 30 ) << 31 );

                multiplier *= FS::MaskedAdd( indexGradient >= int32v( 0 ), a, b ) ^ FS::Cast<float>( ( ( indexGradient >> 28 ) ^ indexOuterVector ) << 31 );
            }

            {
                float32v a = multiplier * FS::SelectHighBit( indexOuterVector, float32v( 2 ), float32v( kRoot3f ) );
                float32v b = FS::Masked( indexOuterVector >= int32v( 0 ), multiplier ) ^ FS::Cast<float>( ( indexOuterVector >> 30 ) << 31 );

                valueX += FS::SelectHighBit( indexOuterVector << 30, b, a );
                valueY += FS::SelectHighBit( indexOuterVector << 30, a, b );
            }
        }
    }

    template<FastSIMD::FeatureSet SIMD = FastSIMD::FeatureSetDefault()>
    FS_FORCEINLINE static void ApplyGradientOuterProductVectorProductCommon( int32v hash31, float32v fX, float32v fY, float32v fZ, float32v multiplier, float32v& valueX, float32v& valueY, float32v& valueZ )
    {
        int32v hashShifted = FS::BitShiftRightZeroExtend( hash31, 1 );
        int32v indexGradient = FS::BitShiftRightZeroExtend( hashShifted * int32v( 12 >> 2 ), 28 ); // [0,12)
        int32v indexOuterVector = ( hashShifted * int32v( 0xAAAAAAAB ) ) & int32v( 0xC0000003 ); // [0,12) in bits 0,1,30,31 // ( -4LL << 30 ) / 3 )
        indexOuterVector |= indexOuterVector >> 28;

        if constexpr( SIMD & FastSIMD::FeatureFlag::AVX512_F )
        {
            float32v gX = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexGradient, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0 ) );
            float32v gY = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexGradient, FS::Constant<float>( 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 0, 0, 0, 0 ) );
            float32v gZ = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexGradient, FS::Constant<float>( 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 0, 0, 0 ) );

            multiplier *= FS::FMulAdd( gZ, fZ, FS::FMulAdd( fY, gY, fX * gX ) );

            valueX = FS::FMulAdd( multiplier, FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexOuterVector, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0 ) ), valueX );
            valueY = FS::FMulAdd( multiplier, FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexOuterVector, FS::Constant<float>( 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 0, 0, 0, 0 ) ), valueY );
            valueZ = FS::FMulAdd( multiplier, FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexOuterVector, FS::Constant<float>( 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 0, 0, 0 ) ), valueZ );
        }
        else
        {
            {
                float32v sign0 = FS::Cast<float>( indexGradient << 31 );
                float32v sign1 = FS::Cast<float>( ( indexGradient >> 1 ) << 31 );

                float32v u;
                if constexpr( SIMD & FastSIMD::FeatureFlag::SSE41 )
                {
                    u = FS::SelectHighBit( indexGradient << ( 31 - 3 ), fY, fX );
                }
                else
                {
                    u = FS::Select( indexGradient >= int32v( 8 ), fY, fX );
                }
                float32v v = FS::Select( indexGradient >= int32v( 4 ), fZ, fY );

                multiplier *= ( u ^ sign0 ) + ( v ^ sign1 );
            }

            {
                indexOuterVector &= int32v( 0xF );

                float32v signed0 = multiplier ^ FS::Cast<float>( indexOuterVector << 31 );
                float32v signed1 = multiplier ^ FS::Cast<float>( ( indexOuterVector >> 1 ) << 31 );

                mask32v notYZ = indexOuterVector < int32v( 8 );
                mask32v notXY = indexOuterVector >= int32v( 4 );

                valueX = FS::MaskedAdd( notYZ, valueX, signed0 );
                valueZ = FS::MaskedAdd( notXY, valueZ, signed1 );
                valueY = FS::InvMaskedAdd( notYZ & notXY, valueY, FS::Select( notXY, signed0, signed1 ) );
            }
        }
    }

    // One component of the 20 gradients for the 4D outer product, the index is in the upper five bits. Gradients [16,20) are [0,4)
    // negated, that sign is left to the caller: it is the sign bit of the index for the whole vector
    template<int AXIS, FastSIMD::FeatureSet SIMD = FastSIMD::FeatureSetDefault()>
    FS_FORCEINLINE static float32v GradientComponentSimplex4D( int32v index )
    {
        static constexpr float kTable[4][16] = {
            { kSkew4f + 1, kSkew4f, kSkew4f, kSkew4f, -1, 1, 0, 0, -1, 0, 1, 0, -1, 0, 0, 1 },
            { kSkew4f, kSkew4f + 1, kSkew4f, kSkew4f, 1, -1, 0, 0, 0, -1, 0, 1, 0, -1, 1, 0 },
            { kSkew4f, kSkew4f, kSkew4f + 1, kSkew4f, 0, 0, -1, 1, 1, 0, -1, 0, 0, 1, -1, 0 },
            { kSkew4f, kSkew4f, kSkew4f, kSkew4f + 1, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, -1 }
        };

        if constexpr( SIMD & ( FastSIMD::FeatureFlag::AVX512_F | FastSIMD::FeatureFlag::AARCH64 ) )
        {
            return LookUp<float32v>( kTable[AXIS], FS::BitShiftRightZeroExtend( index, 27 ) );
        }
        else if constexpr( SIMD & FastSIMD::FeatureFlag::AVX2 )
        {
            using NativeF = typename float32v::DoubledType;

            int32v permuteIndex = FS::BitShiftRightZeroExtend( index, 27 );
            float32v low = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm256_permutevar8x32_ps ), FS::Load<NativeF>( kTable[AXIS] ), permuteIndex );
            float32v high = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm256_permutevar8x32_ps ), FS::Load<NativeF>( kTable[AXIS] + 8 ), permuteIndex );

            // [8,16) << 27. Testing bit 30 with index << 1 instead gets folded into an extra vpmulld by clang
            return FS::Select( index > int32v( 0x3FFFFFFF ), high, low );
        }
        else
        {
            // [4,16) are -1 on axis ( index & 3 ) and 1 on axis ( index & 3 ) ^ ( index >> 2 ), [0,4) are kSkew4 plus 1 on axis index
            int32v indexA = index & int32v( 0x03 << 27 );
            int32v indexB = ( ( index >> 2 ) & int32v( 0x03 << 27 ) ) ^ indexA;
            auto single = indexA == indexB;
            indexA |= FS::Cast<std::int32_t>( single ); // Matches no axis

            float32v component = FS::Masked( single, float32v( kSkew4f ) );
            component = FS::MaskedIncrement( indexB == int32v( AXIS << 27 ), component );
            return FS::MaskedDecrement( indexA == int32v( AXIS << 27 ), component );
        }
    }

    template<FastSIMD::FeatureSet SIMD = FastSIMD::FeatureSetDefault()>
    FN_WARP_HELPER_4D ApplyGradientOuterProductVectorProductSimplex( int32v hash, float32v fX, float32v fY, float32v fZ, float32v fW, float32v multiplier, float32v& valueX, float32v& valueY, float32v& valueZ, float32v& valueW )
    {
        int32v hashShifted = FS::BitShiftRightZeroExtend( hash, 2 );
        int32v indexGradient = hashShifted * int32v( 20 >> 2 ); // [0,20) in the upper five bits
        int32v indexOuterVector = hashShifted * int32v( 0xCCCCCCCD ); // ( -8LL << 29 ) / 5
        indexOuterVector = ( indexOuterVector & int32v( 0xE0000003 ) ) * int32v( 3 | ( 1 << 27 ) ); // [0,20) in the upper five bits, independently of the above

        float32v gX = GradientComponentSimplex4D<0>( indexGradient );
        float32v gY = GradientComponentSimplex4D<1>( indexGradient );
        float32v gZ = GradientComponentSimplex4D<2>( indexGradient );
        float32v gW = GradientComponentSimplex4D<3>( indexGradient );

        multiplier *= Fused::FMulAdd( gW, fW, Fused::FMulAdd( gZ, fZ, Fused::FMulAdd( gY, fY, gX * fX ) ) );
        multiplier ^= FS::Cast<float>( ( indexGradient ^ indexOuterVector ) & int32v( 1 << 31 ) ); // Signs of both gradients

        valueX = Fused::FMulAdd( multiplier, GradientComponentSimplex4D<0>( indexOuterVector ), valueX );
        valueY = Fused::FMulAdd( multiplier, GradientComponentSimplex4D<1>( indexOuterVector ), valueY );
        valueZ = Fused::FMulAdd( multiplier, GradientComponentSimplex4D<2>( indexOuterVector ), valueZ );
        valueW = Fused::FMulAdd( multiplier, GradientComponentSimplex4D<3>( indexOuterVector ), valueW );
    }

    template<FastSIMD::FeatureSet SIMD = FastSIMD::FeatureSetDefault()>
    FS_FORCEINLINE static void ApplyOrthogonalGradientMatrixVectorProductSimplex( int32v hash31, float32v fX, float32v fY, float32v multiplier, float32v& valueX, float32v& valueY )
    {
        int32v index = FS::BitShiftRightZeroExtend( hash31, 1 ) * int32v( 12 >> 2 ); // [0,12) in the upper four bits

        if constexpr( SIMD & FastSIMD::FeatureFlag::AVX512_F )
        {
            index = FS::BitShiftRightZeroExtend( index, 28 );

            float32v gX = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), index, FS::Constant<float>( kSkew2f, -kSkew2f, kSkew2f, -kSkew2f, kSkew2f + 1, -kSkew2f - 1, kSkew2f + 1, -kSkew2f - 1, 1, -1, 1, -1, 0, 0, 0, 0 ) );
            float32v gY = FS::NativeExec<float32v>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), index, FS::Constant<float>( kSkew2f + 1, kSkew2f + 1, -kSkew2f - 1, -kSkew2f - 1, kSkew2f, kSkew2f, -kSkew2f, -kSkew2f, 1, 1, -1, -1, 0, 0, 0, 0 ) );

            valueX = FS::FMulAdd( multiplier, FS::FMulAdd( fY, gY, fX * gX ), valueX );
            multiplier ^= FS::Cast<float>( hash31 << 31 );
            valueY = FS::FMulAdd( multiplier, FS::FMulSub( fY, gX, fX * gY ), valueY );
        }
        else if constexpr( SIMD & ( FastSIMD::FeatureFlag::AVX2 | FastSIMD::FeatureFlag::AARCH64 ) ) // 8 entry tables
        {
            float32v signX = FS::Cast<float>( ( index >> 28 ) << 31 );
            index = FS::BitShiftRightZeroExtend( index, 29 );

            static constexpr float kX[] = { kSkew2f, kSkew2f, kSkew2f + 1, kSkew2f + 1, 1, 1, 0, 0 };
            static constexpr float kY[] = { kSkew2f + 1, -kSkew2f - 1, kSkew2f, -kSkew2f, 1, -1, 0, 0 };
            float32v gX = LookUp<float32v>( kX, index ) ^ signX;
            float32v gY = LookUp<float32v>( kY, index );

            valueX = Fused::FMulAdd( multiplier, Fused::FMulAdd( fY, gY, fX * gX ), valueX );
            multiplier ^= FS::Cast<float>( hash31 << 31 );
            valueY = Fused::FMulAdd( multiplier, Fused::FMulSub( fY, gX, fX * gY ), valueY );
        }
        else
        {
            int32v ofThree = FS::BitShiftRightZeroExtend( index, 30 );
            float32v signX = FS::Cast<float>( ( index >> 28 ) << 31 );
            float32v signY = FS::Cast<float>( ( index >> 29 ) << 31 );

            float32v masked = FS::Masked( index >= int32v( 0 ), float32v( kSkew2f ) );
            float32v gX = FS::MaskedIncrement( ofThree != int32v( 0 ), masked ) ^ signX;
            float32v gY = FS::MaskedIncrement( ofThree != int32v( 1 ), masked ) ^ signY;

            valueX = Fused::FMulAdd( multiplier, Fused::FMulAdd( fY, gY, fX * gX ), valueX );
            multiplier ^= FS::Cast<float>( hash31 << 31 );
            valueY = Fused::FMulAdd( multiplier, Fused::FMulSub( fY, gX, fX * gY ), valueY );
        }
    }

    template<typename I, typename F>
    FS_FORCEINLINE static void ApplyOrthogonalGradientMatrixVectorProductCommon( I hash31, F fX, F fY, F fZ, F multiplier, F& valueX, F& valueY, F& valueZ )
    {
        constexpr float kComponentA = 2.224744871391589f;
        constexpr float kComponentB = -0.224744871391589f;
        constexpr float kComponentC = -1.0f;
        constexpr float kComponentsDE = 1.0f;
        constexpr float kComponentF = 2.0f;

        I hashShifted = FS::BitShiftRightZeroExtend( hash31, 1 );
        I indexFacetBasisWithPermute2 = hashShifted * I( 0xAAAAAAAB ); // [0,3) in the highest two bits, [0,8) in the lowest three bits // ( -4LL << 30 ) / 3
        I indexPermutation2HighBit = ( indexFacetBasisWithPermute2 << 29 ); // & I( 1 << 31 ); // [0,1) in the most significant bit
        I indexPermutation3 = FS::BitShiftRightZeroExtend( hashShifted * I( 3 ), 30 ); // [0,3)
        F finalSign = FS::Cast<float>( hash31 << 31 );

        F valueAB, valueBA, valueC;

        // Only in relaxed builds: the tables add up the products in another order than the other feature sets
        if constexpr( ( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F ) && FastSIMD::IsRelaxed() )
        {
            indexFacetBasisWithPermute2 = FS::NativeExec<I>( []( auto a ){ return _mm512_rol_epi32( a, 2 ); }, indexFacetBasisWithPermute2 );

            const auto tableA_gX = FS::Constant<float>( kComponentA, kComponentA, kComponentC, kComponentC, -kComponentA, -kComponentA, kComponentC, kComponentC, kComponentA, kComponentA, kComponentC, kComponentC, -kComponentA, -kComponentA, kComponentC, kComponentC );
            const auto tableA_gY = FS::Constant<float>( kComponentC, kComponentB, kComponentA, kComponentA, kComponentC, kComponentB, -kComponentA, -kComponentA, kComponentC, -kComponentB, kComponentA, kComponentA, kComponentC, -kComponentB, -kComponentA, -kComponentA );
            const auto tableA_gZ = FS::Constant<float>( kComponentB, kComponentC, kComponentB, kComponentB, kComponentB, kComponentC, kComponentB, kComponentB, -kComponentB, kComponentC, -kComponentB, -kComponentB, -kComponentB, kComponentC, -kComponentB, -kComponentB );

            const auto tableB_gX = FS::Constant<float>( kComponentB, kComponentB, kComponentC, kComponentC, -kComponentB, -kComponentB, kComponentC, kComponentC, kComponentB, kComponentB, kComponentC, kComponentC, -kComponentB, -kComponentB, kComponentC, kComponentC );
            const auto tableB_gY = FS::Constant<float>( kComponentC, kComponentA, kComponentB, kComponentB, kComponentC, kComponentA, -kComponentB, -kComponentB, kComponentC, -kComponentA, kComponentB, kComponentB, kComponentC, -kComponentA, -kComponentB, -kComponentB );
            const auto tableB_gZ = FS::Constant<float>( kComponentA, kComponentC, kComponentA, kComponentA, kComponentA, kComponentC, kComponentA, kComponentA, -kComponentA, kComponentC, -kComponentA, -kComponentA, -kComponentA, kComponentC, -kComponentA, -kComponentA );

            const auto tableC_gX = FS::Constant<float>( kComponentsDE, kComponentsDE, kComponentF, kComponentF, kComponentC, kComponentC, kComponentF, kComponentF, kComponentsDE, kComponentsDE, kComponentF, kComponentF, kComponentC, kComponentC, kComponentF, kComponentF );
            const auto tableC_gY = FS::Constant<float>( kComponentF, kComponentsDE, kComponentsDE, kComponentsDE, kComponentF, kComponentsDE, kComponentC, kComponentC, kComponentF, kComponentC, kComponentsDE, kComponentsDE, kComponentF, kComponentC, kComponentC, kComponentC );
            const auto tableC_gZ = FS::Constant<float>( kComponentsDE, kComponentF, kComponentsDE, kComponentsDE, kComponentsDE, kComponentF, kComponentsDE, kComponentsDE, kComponentC, kComponentF, kComponentC, kComponentC, kComponentC, kComponentF, kComponentC, kComponentC );

            F valueAB_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ), tableA_gX, indexFacetBasisWithPermute2, tableB_gX );
            F valueAB_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ), tableA_gY, indexFacetBasisWithPermute2, tableB_gY );
            F valueAB_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ), tableA_gZ, indexFacetBasisWithPermute2, tableB_gZ );
            valueAB = FS::FMulAdd( valueAB_gZ, fZ, FS::FMulAdd( fY, valueAB_gY, fX * valueAB_gX ) );

            F valueBA_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ), tableB_gX, indexFacetBasisWithPermute2, tableA_gX );
            F valueBA_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ), tableB_gY, indexFacetBasisWithPermute2, tableA_gY );
            F valueBA_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ), tableB_gZ, indexFacetBasisWithPermute2, tableA_gZ );
            valueBA = FS::FMulAdd( valueBA_gZ, fZ, FS::FMulAdd( fY, valueBA_gY, fX * valueBA_gX ) );

            F valueC_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexFacetBasisWithPermute2, tableC_gX );
            F valueC_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexFacetBasisWithPermute2, tableC_gY );
            F valueC_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), indexFacetBasisWithPermute2, tableC_gZ );
            valueC = FS::FMulAdd( valueC_gZ, fZ, FS::FMulAdd( fY, valueC_gY, fX * valueC_gX ) );
        }
        else
        {
            F sign0 = FS::Cast<float>( indexFacetBasisWithPermute2 << 31 );
            F sign1 = FS::Cast<float>( ( indexFacetBasisWithPermute2 << 30 ) & I( 1 << 31 ) );

            auto notYZ = indexFacetBasisWithPermute2;
            auto notXY = indexFacetBasisWithPermute2 << 1;

            // The facet permutes which axis gets which gradient component: ( A, C, B ), ( A, B, C ) with notXY, ( C, A, B ) with notYZ
            // ( never both, hash31 has a clear sign bit so the top two bits are [0,3) ). Apply that permutation to f once instead of
            // selecting every component of the three gradients
            F fA = FS::SelectHighBit( notYZ, fY, fX );
            F fB = FS::SelectHighBit( notXY, fY, fZ );
            F fC = FS::SelectHighBit( notYZ, fX, FS::SelectHighBit( notXY, fZ, fY ) );
            F productC = fC * F( kComponentC );

            F valueA = Fused::FMulAdd( F( kComponentA ) ^ sign0, fA, Fused::FMulAdd( F( kComponentB ) ^ sign1, fB, productC ) );
            F valueB = Fused::FMulAdd( F( kComponentB ) ^ sign0, fA, Fused::FMulAdd( F( kComponentA ) ^ sign1, fB, productC ) );
            valueC = Fused::FMulAdd( F( kComponentsDE ) ^ sign0, fA, Fused::FMulAdd( F( kComponentsDE ) ^ sign1, fB, fC * F( kComponentF ) ) );

            valueAB = FS::SelectHighBit( indexPermutation2HighBit, valueB, valueA );
            valueBA = FS::SelectHighBit( indexPermutation2HighBit, valueA, valueB );
        }

        multiplier ^= finalSign;
        valueX = Fused::FMulAdd( multiplier, FS::Select( indexPermutation3 == I( 0 ), valueC, valueAB ), valueX );
        valueY = Fused::FMulAdd( multiplier, FS::Select( indexPermutation3 == I( 1 ), valueC, FS::Select( indexPermutation3 == I( 2 ), valueBA, valueAB ) ), valueY );
        valueZ = Fused::FMulAdd( multiplier, FS::Select( indexPermutation3 == I( 2 ), valueC, valueBA ), valueZ );
    }

    template<FastSIMD::FeatureSet SIMD, typename I, typename F>
    FS_FORCEINLINE static void ApplyOrthogonalGradientMatrixVectorProductSimplexImpl( I hash31, F fX, F fY, F fZ, F fW, F multiplier, F& valueX, F& valueY, F& valueZ, F& valueW )
    {
        constexpr float kComponentPairwiseIndexedNegativeAB = -0.375999676691291f;
        constexpr float kComponentPairwiseUnindexedFillerAB = 0.222726847849776f;
        constexpr float kComponentPairwiseIndexedPositiveD = -kSkew4f;
        constexpr float kComponentPairwiseUnindexedD = kSkew4f;

        constexpr float kDeltaPairwiseToSingleAB = -0.124000323308709f;
        constexpr float kDeltaPairwiseToSingleD = 0.190983005625053f;
        constexpr float kDeltaSingleToExtra = kSkew4f;
        constexpr float kDeltaPairwiseABToC = 0.437016024448821f;
        constexpr float kDeltaUnindexedFillerToDiagonal = -kRoot2f;

        constexpr float kDeltaPairwiseToSingleExtraAB = kDeltaPairwiseToSingleAB + kDeltaSingleToExtra;
        constexpr float kDeltaPairwiseToSingleExtraD = kDeltaPairwiseToSingleD + kDeltaSingleToExtra;

        constexpr float sIdxABC = kComponentPairwiseIndexedNegativeAB + kDeltaPairwiseToSingleAB;
        constexpr float sDiagABC = kComponentPairwiseUnindexedFillerAB + kDeltaPairwiseToSingleAB + kDeltaUnindexedFillerToDiagonal;
        constexpr float sFillABC = kComponentPairwiseUnindexedFillerAB + kDeltaPairwiseToSingleAB;
        constexpr float sIdxD = kComponentPairwiseIndexedPositiveD + kDeltaPairwiseToSingleD - 1;
        constexpr float sFillD = kComponentPairwiseUnindexedD + kDeltaPairwiseToSingleD;

        constexpr float pIdxPosAB = kComponentPairwiseIndexedNegativeAB + 1;
        constexpr float pIdxNegAB = kComponentPairwiseIndexedNegativeAB;
        constexpr float pFillAB = kComponentPairwiseUnindexedFillerAB;
        constexpr float pDiagAB = kComponentPairwiseUnindexedFillerAB + kDeltaUnindexedFillerToDiagonal;
        constexpr float pIdxPosC = kComponentPairwiseIndexedNegativeAB + kDeltaPairwiseABToC + 1;
        constexpr float pIdxNegC = kComponentPairwiseIndexedNegativeAB + kDeltaPairwiseABToC;
        constexpr float pFillC = kComponentPairwiseUnindexedFillerAB + kDeltaPairwiseABToC;
        constexpr float pIdxPosD = kComponentPairwiseIndexedPositiveD;
        constexpr float pIdxNegD = kComponentPairwiseIndexedPositiveD - 1;
        constexpr float pFillD = kComponentPairwiseUnindexedD;

        constexpr float eIdxABC = kComponentPairwiseIndexedNegativeAB + kDeltaPairwiseToSingleExtraAB + 1;
        constexpr float eDiagABC = kComponentPairwiseUnindexedFillerAB + kDeltaPairwiseToSingleExtraAB + kDeltaUnindexedFillerToDiagonal;
        constexpr float eFillABC = kComponentPairwiseUnindexedFillerAB + kDeltaPairwiseToSingleExtraAB;
        constexpr float eIdxD = kComponentPairwiseIndexedPositiveD + kDeltaPairwiseToSingleExtraD;
        constexpr float eFillD = kComponentPairwiseUnindexedD + kDeltaPairwiseToSingleExtraD;

        I hashShifted = FS::BitShiftRightZeroExtend( hash31, 2 );
        I indexBasis = hashShifted * I( 20 >> 2 ); // [0,20) << 27
        I indexPermutation3 = ( hashShifted * I( 0xD5555556 ) ) >> 29; // [0,3] // ( -4LL << 29 ) / 3
        I indexPermutation8 = indexBasis >> 24; // & I( 0x07 );
        F finalSign = FS::Cast<float>( hash31 << 31 );

        F valueA, valueB, valueC, valueD;

        if constexpr( ( SIMD & FastSIMD::FeatureFlag::AVX512_F ) && FastSIMD::IsRelaxed() ) // As in 3D
        {
            indexBasis >>= 27;

            F valueA_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sIdxABC, sDiagABC, sDiagABC, sDiagABC, pIdxPosAB, pIdxNegAB, pDiagAB, pDiagAB, pIdxPosAB, pDiagAB, pIdxNegAB, pDiagAB, pIdxPosAB, pDiagAB, pDiagAB, pIdxNegAB ), indexBasis,
                FS::Constant<float>( eIdxABC, eDiagABC, eDiagABC, eDiagABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueB_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sIdxABC, sFillABC, sFillABC, sFillABC, pIdxPosAB, pIdxNegAB, pFillAB, pFillAB, pIdxPosAB, pFillAB, pIdxNegAB, pFillAB, pIdxPosAB, pFillAB, pFillAB, pIdxNegAB ), indexBasis,
                FS::Constant<float>( eIdxABC, eFillABC, eFillABC, eFillABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueC_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sIdxABC, sFillABC, sFillABC, sFillABC, pIdxPosC, pIdxNegC, pFillC, pFillC, pIdxPosC, pFillC, pIdxNegC, pFillC, pIdxPosC, pFillC, pFillC, pIdxNegC ), indexBasis,
                FS::Constant<float>( eIdxABC, eFillABC, eFillABC, eFillABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueD_gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sIdxD, sFillD, sFillD, sFillD, pIdxPosD, pIdxNegD, pFillD, pFillD, pIdxPosD, pFillD, pIdxNegD, pFillD, pIdxPosD, pFillD, pFillD, pIdxNegD ), indexBasis,
                FS::Constant<float>( eIdxD, eFillD, eFillD, eFillD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );

            valueA = valueA_gX * fX;
            valueB = valueB_gX * fX;
            valueC = valueC_gX * fX;
            valueD = valueD_gX * fX;

            F valueA_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sDiagABC, sIdxABC, sFillABC, sFillABC, pIdxNegAB, pIdxPosAB, pFillAB, pFillAB, pDiagAB, pIdxPosAB, pDiagAB, pIdxNegAB, pDiagAB, pIdxPosAB, pIdxNegAB, pDiagAB ), indexBasis,
                FS::Constant<float>( eDiagABC, eIdxABC, eFillABC, eFillABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueB_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillABC, sIdxABC, sDiagABC, sDiagABC, pIdxNegAB, pIdxPosAB, pDiagAB, pDiagAB, pFillAB, pIdxPosAB, pFillAB, pIdxNegAB, pFillAB, pIdxPosAB, pIdxNegAB, pFillAB ), indexBasis,
                FS::Constant<float>( eFillABC, eIdxABC, eDiagABC, eDiagABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueC_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillABC, sIdxABC, sFillABC, sFillABC, pIdxNegC, pIdxPosC, pFillC, pFillC, pFillC, pIdxPosC, pFillC, pIdxNegC, pFillC, pIdxPosC, pIdxNegC, pFillC ), indexBasis,
                FS::Constant<float>( eFillABC, eIdxABC, eFillABC, eFillABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueD_gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillD, sIdxD, sFillD, sFillD, pIdxNegD, pIdxPosD, pFillD, pFillD, pFillD, pIdxPosD, pFillD, pIdxNegD, pFillD, pIdxPosD, pIdxNegD, pFillD ), indexBasis,
                FS::Constant<float>( eFillD, eIdxD, eFillD, eFillD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );

            valueA = FS::FMulAdd( valueA_gY, fY, valueA );
            valueB = FS::FMulAdd( valueB_gY, fY, valueB );
            valueC = FS::FMulAdd( valueC_gY, fY, valueC );
            valueD = FS::FMulAdd( valueD_gY, fY, valueD );

            F valueA_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillABC, sFillABC, sIdxABC, sFillABC, pDiagAB, pDiagAB, pIdxPosAB, pIdxNegAB, pIdxNegAB, pFillAB, pIdxPosAB, pFillAB, pFillAB, pIdxNegAB, pIdxPosAB, pFillAB ), indexBasis,
                FS::Constant<float>( eFillABC, eFillABC, eIdxABC, eFillABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueB_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sDiagABC, sDiagABC, sIdxABC, sFillABC, pFillAB, pFillAB, pIdxPosAB, pIdxNegAB, pIdxNegAB, pDiagAB, pIdxPosAB, pDiagAB, pDiagAB, pIdxNegAB, pIdxPosAB, pDiagAB ), indexBasis,
                FS::Constant<float>( eDiagABC, eDiagABC, eIdxABC, eFillABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueC_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillABC, sFillABC, sIdxABC, sDiagABC, pFillC, pFillC, pIdxPosC, pIdxNegC, pIdxNegC, pFillC, pIdxPosC, pFillC, pFillC, pIdxNegC, pIdxPosC, pFillC ), indexBasis,
                FS::Constant<float>( eFillABC, eFillABC, eIdxABC, eDiagABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueD_gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillD, sFillD, sIdxD, sFillD, pFillD, pFillD, pIdxPosD, pIdxNegD, pIdxNegD, pFillD, pIdxPosD, pFillD, pFillD, pIdxNegD, pIdxPosD, pFillD ), indexBasis,
                FS::Constant<float>( eFillD, eFillD, eIdxD, eFillD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );

            valueA = FS::FMulAdd( valueA_gZ, fZ, valueA );
            valueB = FS::FMulAdd( valueB_gZ, fZ, valueB );
            valueC = FS::FMulAdd( valueC_gZ, fZ, valueC );
            valueD = FS::FMulAdd( valueD_gZ, fZ, valueD );

            F valueA_gW = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillABC, sFillABC, sFillABC, sIdxABC, pFillAB, pFillAB, pIdxNegAB, pIdxPosAB, pFillAB, pIdxNegAB, pFillAB, pIdxPosAB, pIdxNegAB, pFillAB, pFillAB, pIdxPosAB ), indexBasis,
                FS::Constant<float>( eFillABC, eFillABC, eFillABC, eIdxABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueB_gW = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillABC, sFillABC, sFillABC, sIdxABC, pDiagAB, pDiagAB, pIdxNegAB, pIdxPosAB, pDiagAB, pIdxNegAB, pDiagAB, pIdxPosAB, pIdxNegAB, pDiagAB, pDiagAB, pIdxPosAB ), indexBasis,
                FS::Constant<float>( eFillABC, eFillABC, eFillABC, eIdxABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueC_gW = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sDiagABC, sDiagABC, sDiagABC, sIdxABC, pFillC, pFillC, pIdxNegC, pIdxPosC, pFillC, pIdxNegC, pFillC, pIdxPosC, pIdxNegC, pFillC, pFillC, pIdxPosC ), indexBasis,
                FS::Constant<float>( eDiagABC, eDiagABC, eDiagABC, eIdxABC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );
            F valueD_gW = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutex2var_ps ),
                FS::Constant<float>( sFillD, sFillD, sFillD, sIdxD, pFillD, pFillD, pIdxNegD, pIdxPosD, pFillD, pIdxNegD, pFillD, pIdxPosD, pIdxNegD, pFillD, pFillD, pIdxPosD ), indexBasis,
                FS::Constant<float>( eFillD, eFillD, eFillD, eIdxD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
            );

            valueA = FS::FMulAdd( valueA_gW, fW, valueA );
            valueB = FS::FMulAdd( valueB_gW, fW, valueB );
            valueC = FS::FMulAdd( valueC_gW, fW, valueC );
            valueD = FS::FMulAdd( valueD_gW, fW, valueD );
        }
        else
        {
            // Every basis gives the axes four roles: the ( positive ) indexed axis, the first and second unindexed axes and
            // either the negative indexed axis ( pairwise ) or the third unindexed axis ( single/extra ). With f gathered in
            // role order the gradients only depend on that case, A and B add the diagonal delta on the first/second unindexed axis.
            // The role axes are a 16 entry table ( [16,20) use the same axes as [0,4) ), two bits per role from the top bit down
            I roleAxes;
            if constexpr( ( SIMD & ( FastSIMD::FeatureFlag::SSE41 | FastSIMD::FeatureFlag::AARCH64 ) ) && !( SIMD & FastSIMD::FeatureFlag::AVX512_F ) )
            {
                // Byte shuffle the table into the top byte, the other bytes of the shuffle index have the high bit set and become 0
                static constexpr std::int32_t kRoleAxes[4] = { (int)0xC6874B1B, (int)0xC6876C2D, (int)0xC99C4B1E, (int)0xD88D4E1B };
                I shuffleIndex = ( FS::BitShiftRightZeroExtend( indexBasis, 3 ) & I( 0x0F000000 ) ) | I( 0x00808080 );

                if constexpr( SIMD & FastSIMD::FeatureFlag::AVX2 )
                {
                    roleAxes = FS::NativeExec<I>( FS_BIND_INTRINSIC( _mm256_shuffle_epi8 ),
                        FS::Constant<std::int32_t>( 0xC6874B1B, 0xC6876C2D, 0xC99C4B1E, 0xD88D4E1B, 0xC6874B1B, 0xC6876C2D, 0xC99C4B1E, 0xD88D4E1B ), shuffleIndex );
                }
                else if constexpr( SIMD & FastSIMD::FeatureFlag::SSE41 )
                {
                    roleAxes = FS::NativeExec<I>( FS_BIND_INTRINSIC( _mm_shuffle_epi8 ), FS::Load<I>( kRoleAxes ), shuffleIndex );
                }
                else
                {
                    roleAxes = LookUpBytes<16>( kRoleAxes, shuffleIndex );
                }
            }
            else
            {
                constexpr std::uint32_t kRoleAxes[16] = { 0x1B, 0x4B, 0x87, 0xC6, 0x2D, 0x6C, 0x87, 0xC6, 0x1E, 0x4B, 0x9C, 0xC9, 0x1B, 0x4E, 0x8D, 0xD8 };

                std::int32_t lanes[I::ElementCount];
                FS::Store( lanes, indexBasis );
                for( std::int32_t& lane : lanes ) lane = (std::int32_t)( kRoleAxes[lane >> 27 & 15] << 24 );
                roleAxes = FS::Load<I>( lanes );
            }

            auto gatherRole = [&]( I axisBits )
            {
                I lowBit = axisBits << 1;
                return FS::SelectHighBit( axisBits, FS::SelectHighBit( lowBit, fW, fZ ), FS::SelectHighBit( lowBit, fY, fX ) );
            };

            F f0 = gatherRole( roleAxes );
            F f1 = gatherRole( roleAxes << 2 );
            F f2 = gatherRole( roleAxes << 4 );
            F f3 = gatherRole( roleAxes << 6 );
            F f12 = f1 + f2;

            // Single or extra ( [0,4) << 27, or [16,20) << 27 which is negative )
            auto singleLayout = indexBasis < I( 4 << 27 );

            auto caseConstant = [&]( float pairwise, float single, float extra )
            {
                if constexpr( ( SIMD & FastSIMD::FeatureFlag::AVX2 ) && !( SIMD & FastSIMD::FeatureFlag::AVX512_F ) )
                {
                    // Low 3 bits: 0 pairwise, 7 single, 6 extra
                    I caseIndex = FS::Cast<std::int32_t>( singleLayout ) + FS::Cast<std::int32_t>( indexBasis < I( 0 ) );
                    return FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar8x32_ps ), FS::Constant<float>( pairwise, 0, 0, 0, 0, 0, extra, single ), caseIndex );
                }
                else
                {
                    return FS::Select( singleLayout, FS::SelectHighBit( indexBasis, F( extra ), F( single ) ), F( pairwise ) );
                }
            };

            F valueAB = Fused::FMulAdd( caseConstant( pIdxNegAB, sFillABC, eFillABC ), f3, Fused::FMulAdd( caseConstant( pFillAB, sFillABC, eFillABC ), f12, caseConstant( pIdxPosAB, sIdxABC, eIdxABC ) * f0 ) );
            valueA = Fused::FMulAdd( F( kDeltaUnindexedFillerToDiagonal ), f1, valueAB );
            valueB = Fused::FMulAdd( F( kDeltaUnindexedFillerToDiagonal ), f2, valueAB );
            valueC = Fused::FMulAdd( caseConstant( pIdxNegC, sDiagABC, eDiagABC ), f3, Fused::FMulAdd( caseConstant( pFillC, sFillABC, eFillABC ), f12, caseConstant( pIdxPosC, sIdxABC, eIdxABC ) * f0 ) );
            valueD = Fused::FMulAdd( caseConstant( pIdxNegD, sFillD, eFillD ), f3, Fused::FMulAdd( caseConstant( pFillD, sFillD, eFillD ), f12, caseConstant( pIdxPosD, sIdxD, eIdxD ) * f0 ) );
        }

        I valueIndexX = ( indexPermutation8 >> 1 ); // & I( 0x3 );
        I valueIndexY = ( FS::Increment( valueIndexX ) + indexPermutation3 ); // & I( 0x3 );
        I valueIndexZ = indexPermutation8 & I( 0x1 );
        valueIndexZ = ( FS::Increment( valueIndexX ) + FS::MaskedIncrement( valueIndexZ >= indexPermutation3, valueIndexZ ) ); // & I( 0x3 );
        I valueIndexSumXYZ = valueIndexX + valueIndexY + valueIndexZ;

        multiplier ^= finalSign;
        valueX = Fused::FMulAdd( multiplier, FS::SelectHighBit( valueIndexX << 31, FS::SelectHighBit( valueIndexX << 30, valueD, valueB ), FS::SelectHighBit( valueIndexX << 30, valueC, valueA ) ), valueX );
        valueY = Fused::FMulAdd( multiplier, FS::SelectHighBit( valueIndexY << 31, FS::SelectHighBit( valueIndexY << 30, valueD, valueB ), FS::SelectHighBit( valueIndexY << 30, valueC, valueA ) ), valueY );
        valueZ = Fused::FMulAdd( multiplier, FS::SelectHighBit( valueIndexZ << 31, FS::SelectHighBit( valueIndexZ << 30, valueD, valueB ), FS::SelectHighBit( valueIndexZ << 30, valueC, valueA ) ), valueZ );
        valueW = Fused::FMulAdd( multiplier, FS::SelectHighBit( valueIndexSumXYZ << 31, FS::SelectHighBit( valueIndexSumXYZ << 30, valueD, valueB ), FS::SelectHighBit( valueIndexSumXYZ << 30, valueA, valueC ) ), valueW );
    }

    template<FastSIMD::FeatureSet SIMD = FastSIMD::FeatureSetDefault()>
    FN_WARP_HELPER_4D ApplyOrthogonalGradientMatrixVectorProductSimplex( int32v hash31, float32v fX, float32v fY, float32v fZ, float32v fW, float32v multiplier, float32v& valueX, float32v& valueY, float32v& valueZ, float32v& valueW )
    {
        if constexpr( SIMD & FastSIMD::FeatureFlag::AVX512_F )
        {
            ApplyOrthogonalGradientMatrixVectorProductSimplexImpl<SIMD>( hash31, fX, fY, fZ, fW, multiplier, valueX, valueY, valueZ, valueW );
        }
        else // Process each native register half separately, skipping halves with no contribution
        {
            if( FS::AnyMask( multiplier.v0 != float32v::DoubledType( 0 ) ) )
            {
                ApplyOrthogonalGradientMatrixVectorProductSimplexImpl<SIMD>( hash31.v0, fX.v0, fY.v0, fZ.v0, fW.v0, multiplier.v0, valueX.v0, valueY.v0, valueZ.v0, valueW.v0 );
            }
            if( FS::AnyMask( multiplier.v1 != float32v::DoubledType( 0 ) ) )
            {
                ApplyOrthogonalGradientMatrixVectorProductSimplexImpl<SIMD>( hash31.v1, fX.v1, fY.v1, fZ.v1, fW.v1, multiplier.v1, valueX.v1, valueY.v1, valueZ.v1, valueW.v1 );
            }
        }
    }

    // Sums the vector contributions of the vertices of a lattice walk
    template<VectorizationScheme SCHEME, size_t N, typename F, typename I>
    struct VectorContributionSum
    {
        static constexpr bool kOrthogonal = SCHEME == VectorizationScheme::OrthogonalGradientMatrix;

        std::array<F, N> value;

        FS_FORCEINLINE VectorContributionSum() { value.fill( F( 0 ) ); }

        FS_FORCEINLINE void operator()( I key, F falloff, F dx, F dy )
        {
            if constexpr( kOrthogonal ) ApplyOrthogonalGradientMatrixVectorProductSimplex( HashPrimes( key ), dx, dy, falloff, value[0], value[1] );
            else ApplyGradientOuterProductVectorProductSimplex( HashPrimes( key ), dx, dy, falloff, value[0], value[1] );
        }

        FS_FORCEINLINE void operator()( I key, F falloff, F dx, F dy, F dz )
        {
            if constexpr( kOrthogonal ) ApplyOrthogonalGradientMatrixVectorProductCommon( HashPrimes( key ), dx, dy, dz, falloff, value[0], value[1], value[2] );
            else ApplyGradientOuterProductVectorProductCommon( HashPrimes( key ), dx, dy, dz, falloff, value[0], value[1], value[2] );
        }

        FS_FORCEINLINE void operator()( I key, F falloff, F dx, F dy, F dz, F dw )
        {
            if constexpr( kOrthogonal ) ApplyOrthogonalGradientMatrixVectorProductSimplex( HashPrimes( key ), dx, dy, dz, dw, falloff, value[0], value[1], value[2], value[3] );
            else ApplyGradientOuterProductVectorProductSimplex( HashPrimes( key ), dx, dy, dz, dw, falloff, value[0], value[1], value[2], value[3] );
        }
    };

    // The warp vector of both nodes, at most 1 long. Except for two cases of DomainWarpSimplex, their fix would change the output:
    // GradientOuterProduct 3D is up to 1.73 long, a reflection needs the factor -2/3. OrthogonalGradientMatrix 4D is up to 1.6 long
    template<VectorizationScheme SCHEME, bool SUPER, typename... P>
    FS_FORCEINLINE static std::array<float32v, sizeof...( P )> SimplexWarpVector( int32v seed, P... pos )
    {
        constexpr int N = sizeof...( P );
        constexpr double kBounding[2][2][3] = { // 2D, 3D, 4D
            { { 70.1480577066486, 16.281631889139874, 30.88161777516092 }, // Simplex, OrthogonalGradientMatrix
              { 49.918426513671875 / 2, 32.69428253173828125 / kRoot2, 33.653125584827855 / kRoot2 } }, // Simplex, GradientOuterProduct
            { { 12.814453124999995, 37.63698669623629, 48.80058117543753 }, // SuperSimplex, OrthogonalGradientMatrix
              { 9.28993664146183 / 2, 144.736422163332608 / kRoot2, 115.21625311930542 / kRoot2 } } }; // SuperSimplex, GradientOuterProduct

        using Sum = VectorContributionSum<SCHEME, N, float32v, int32v>;
        std::array<float32v, N> value;
        if constexpr( SUPER ) value = SumSuperSimplexVertices<Sum>( seed, pos... );
        else value = SumSimplexVertices<Sum>( seed, pos... );

        // The 3D outer products are reflected, that matches the gradient orientation
        if constexpr( SCHEME == VectorizationScheme::GradientOuterProduct && N == 3 )
        {
            float32v delta = float32v( SUPER ? -2.0f / 3.0f : -1.0f ) * ( value[0] + value[1] + value[2] );
            for( float32v& v : value ) v += delta;
        }
        for( float32v& v : value ) v *= float32v( (float)kBounding[SUPER][(int)SCHEME][N - 2] );
        return value;
    }

    template<bool SUPER, typename... P>
    FS_FORCEINLINE static std::array<float32v, sizeof...( P )> SimplexWarpVector( VectorizationScheme scheme, int32v seed, P... pos )
    {
        if( scheme == VectorizationScheme::GradientOuterProduct )
        {
            return SimplexWarpVector<VectorizationScheme::GradientOuterProduct, SUPER>( seed, pos... );
        }
        return SimplexWarpVector<VectorizationScheme::OrthogonalGradientMatrix, SUPER>( seed, pos... );
    }
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainWarpSimplex, SIMD> final : public virtual DomainWarpSimplex, public DispatchClass<DomainWarp, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->template WarpGenT<DispatchClass>( seed, pos... );
    }

public:
    template<typename... P>
    FS_FORCEINLINE std::array<float32v, sizeof...( P )> WarpVector( int32v seed, P... pos ) const
    {
        return SimplexWarpVector<false>( mVectorizationScheme, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainWarpSuperSimplex, SIMD> final : public virtual DomainWarpSuperSimplex, public DispatchClass<DomainWarp, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->template WarpGenT<DispatchClass>( seed, pos... );
    }

public:
    template<typename... P>
    FS_FORCEINLINE std::array<float32v, sizeof...( P )> WarpVector( int32v seed, P... pos ) const
    {
        return SimplexWarpVector<true>( mVectorizationScheme, seed, pos... );
    }
};
