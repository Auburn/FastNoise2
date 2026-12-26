#pragma once
#include <type_traits>
#include <utility>

#include "LatticeBlock.inl"

namespace FastNoise
{
    // Perlin, Value and DomainWarpGradient interpolate between the 2^D corners of a lattice cell, GenLattice() does that for all of
    // them. Corner C is on the upper side of axis A if bit A of C is set, bit 0 = x.
    // The corners of all lanes are hashed separately (LatticeCorners), or looked up in a 4 x 2 (x 2 x 2) block of lattice points
    // (LatticeBlock) if IsLatticeBlock()

    // Dimensions in which a noise uses lattice blocks. The gaps are deliberate, blocks were tried there: they measured slower, on
    // AVX512 because 32 lanes often span more than one block, or gained less on grids than the check costs on other input
    struct LatticeBlockDims
    {
        int sse41, avx2, avx512, aarch64;
    };

    static constexpr int k2D = 1 << 2, k3D = 1 << 3, k4D = 1 << 4;
    static constexpr LatticeBlockDims kPerlinBlocks       = { k3D | k4D, k2D | k3D | k4D, k3D | k4D, k3D | k4D };
    static constexpr LatticeBlockDims kValueBlocks        = { 0,         k3D | k4D,       0,         0 };
    static constexpr LatticeBlockDims kWarpGradientBlocks = { 0,         k3D,             0,         0 };

    template<typename I>
    static constexpr bool UseLatticeBlocks( LatticeBlockDims dims, int d )
    {
        constexpr auto SIMD = I::FeatureFlags;
        int use = ( SIMD & FastSIMD::FeatureFlag::AVX512_F ) ? dims.avx512 :
            ( SIMD & FastSIMD::FeatureFlag::AARCH64 ) ? dims.aarch64 :
            ( SIMD & FastSIMD::FeatureFlag::AVX2 ) ? dims.avx2 :
            ( SIMD & FastSIMD::FeatureFlag::SSE41 ) && !( SIMD & FastSIMD::FeatureFlag::AVX ) ? dims.sse41 : 0;
        return use >> d & 1;
    }

    // The corners of every lane's own cell
    template<typename NOISE, typename F, typename I, size_t... AXIS>
    struct LatticeCorners
    {
        I seed, primed[sizeof...( AXIS )][2];
        F offset[sizeof...( AXIS )][2];

        FS_FORCEINLINE LatticeCorners( const I& seed, const I* cell, const F* cellOffset ) : seed( seed )
        {
            ( ( primed[AXIS][0] = cell[AXIS] * I( Primes::Lookup[AXIS] ) ), ... );
            ( ( primed[AXIS][1] = primed[AXIS][0] + I( Primes::Lookup[AXIS] ) ), ... );
            ( ( offset[AXIS][0] = cellOffset[AXIS] ), ... );
            ( ( offset[AXIS][1] = cellOffset[AXIS] - F( 1 ) ), ... );
        }

        template<int C>
        FS_FORCEINLINE auto Corner()
        {
            return NOISE::Corner( NOISE::Hash( seed, ( primed[AXIS][C >> AXIS & 1] ^ ... ) ), offset[AXIS][C >> AXIS & 1]... );
        }
    };

    // CORNERS is LatticeCorners or LatticeBlock, the corners have to be visited in order

    template<int D, int C = 0, typename CORNERS, typename F>
    FS_FORCEINLINE static F LerpCorners( CORNERS& corners, const F* t )
    {
        if constexpr( D == 0 )
        {
            return corners.template Corner<C>();
        }
        else
        {
            F lower = LerpCorners<D - 1, C>( corners, t );
            F upper = LerpCorners<D - 1, C | 1 << ( D - 1 )>( corners, t );
            return Lerp( lower, upper, t[D - 1] );
        }
    }

    template<int C = 0, typename CORNERS, typename F, size_t D, size_t... AXIS>
    FS_FORCEINLINE static void AddCorners( std::array<F, D>& sum, CORNERS& corners, const F ( &weights )[D][2], std::index_sequence<AXIS...> axis )
    {
        F weight = ( ... * weights[AXIS][C >> AXIS & 1] );
        std::array<F, D> value = corners.template Corner<C>();
        ( ( sum[AXIS] = Fused::FMulAdd( weight, value[AXIS], sum[AXIS] ) ), ... );

        if constexpr( C + 1 < 1 << D )
        {
            AddCorners<C + 1>( sum, corners, weights, axis );
        }
    }

    template<typename CORNERS, typename F, size_t... AXIS>
    FS_FORCEINLINE static auto InterpolateCorners( CORNERS corners, const F* t, std::index_sequence<AXIS...> axis )
    {
        if constexpr( std::is_same_v<decltype( corners.template Corner<0>() ), F> )
        {
            return LerpCorners<sizeof...( AXIS )>( corners, t );
        }
        else
        {
            // The values of a vector share the corner weights: a weighted sum, interpolating each measured 7-15% slower on AVX512
            std::array<F, sizeof...( AXIS )> sum = { ( (void)AXIS, F( 0 ) )... };
            AddCorners( sum, corners, { { F( 1 ) - t[AXIS], t[AXIS] }... }, axis );
            return sum;
        }
    }

    // NOISE has
    //   Hash( seed, primed )       hash of a corner, primed are its primed coordinates combined
    //   Corner( hash, offset... )  value of the corner for a position at offset from it: a register, or a std::array with one per axis
    //   kUsesOffset                if Corner() depends on the offset. It has to be linear and add the x part last, blocks then round the same
    //   Fade( t )                  interpolation curve
    //   kBlocks                    dimensions to use lattice blocks in
    //   kSplit4D                   on AVX2 and AVX512, evaluate the native halves of 4D positions separately. There are more live values
    //                              than registers, this spills less. Slower if the corners are cheap
    template<typename NOISE, typename I, typename F, size_t D, size_t... AXIS>
    FS_FORCEINLINE static auto GenLattice( I seed, const F ( &pos )[D], std::index_sequence<AXIS...> axis )
    {
        if constexpr( NOISE::kSplit4D && D == 4 && ( F::FeatureFlags & FastSIMD::FeatureFlag::AVX2 ) && !FS::IsNativeV<F> )
        {
            auto half0 = GenLattice<NOISE>( seed.v0, { pos[AXIS].v0... }, axis );
            auto half1 = GenLattice<NOISE>( seed.v1, { pos[AXIS].v1... }, axis );

            if constexpr( std::is_same_v<decltype( half0 ), typename F::DoubledType> ) return F( half0, half1 );
            else return std::array<F, D>{ F( half0[AXIS], half1[AXIS] )... };
        }
        else
        {
            F floored[] = { FS::Floor( pos[AXIS] )... };
            I cell[] = { FloorToInt( pos[AXIS], floored[AXIS] )... };
            F offset[] = { ( pos[AXIS] - floored[AXIS] )... };
            F t[] = { NOISE::Fade( offset[AXIS] )... };

            if constexpr( UseLatticeBlocks<I>( NOISE::kBlocks, D ) )
            {
                // If the offset is used the lanes have to share it on the other axes, not only the cell
                I xOffset;
                if( IsLatticeBlock( xOffset, seed, ( AXIS && NOISE::kUsesOffset ? FS::Cast<std::int32_t>( pos[AXIS] ) : cell[AXIS] )... ) )
                {
                    return InterpolateCorners( LatticeBlock<NOISE, F, I, AXIS...>( seed, cell, offset, xOffset ), t, axis );
                }
            }

            return InterpolateCorners( LatticeCorners<NOISE, F, I, AXIS...>( seed, cell, offset ), t, axis );
        }
    }
}
