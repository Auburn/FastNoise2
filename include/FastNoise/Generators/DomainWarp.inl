#include <tuple>

#include "DomainWarp.h"
#include "CubicLattice.inl"

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainWarp, SIMD> : public virtual DomainWarp, public DispatchClass<Seeded<ScalableGenerator>, SIMD>
{
    using GenResult = typename DispatchClass<Generator, SIMD>::GenResult;

    // Each final warp class implements WarpVector( seed, x, y[, z[, w]] ): the warp vector at scaled positions as a std::array,
    // every axis in [-1, 1] except for a case of DomainWarpSimplex, see SimplexWarpVector(). Seed offset, amplitude, axis scale and strength are the same for all of them and only applied here.
    // Adds the scaled vector to the positions in out and returns its squared length before scaling
    template<typename WARP, typename... P>
    static GenResult FS_VECTORCALL WarpFn( const DispatchClass* warp, float32v* out, int32v seed, float32v warpAmp, P... pos )
    {
        const WARP& self = *static_cast<const WARP*>( warp );
        std::array<float32v, sizeof...( P )> warpVector = self.WarpVector( seed + int32v( self.mSeedOffset ), pos... );

        float32v strength( 0 );
        for( size_t i = 0; i < sizeof...( P ); i++ )
        {
            out[i] = Fused::FMulAdd( warpVector[i], warpAmp * float32v( self.mAxisScale[i] ), out[i] );
            strength = Fused::FMulAdd( warpVector[i], warpVector[i], strength );
        }
        return DispatchClass<Generator, SIMD>::ToGenResult( strength );
    }

    template<typename... P>
    using WarpFnPtr = GenResult( FS_VECTORCALL* )( const DispatchClass*, float32v*, int32v, float32v, P... );

    std::tuple<WarpFnPtr<float32v, float32v>, WarpFnPtr<float32v, float32v, float32v>, WarpFnPtr<float32v, float32v, float32v, float32v>> mWarpFns;

    template<typename WARP, size_t... I>
    static FS_FORCEINLINE float32v WarpedSource( const WARP& self, std::index_sequence<I...>, int32v seed, const float32v* warpPos )
    {
        return self.GetSourceValue( self.mSource, seed, warpPos[I]... );
    }

protected:
    // Called by the constructor of the final class, sets its Warp functions along with its Gen functions
    template<typename WARP>
    void SetGenFns()
    {
        DispatchClass<Generator, SIMD>::template SetGenFns<WARP>();
        mWarpFns = { &WarpFn<WARP, float32v, float32v>, &WarpFn<WARP, float32v, float32v, float32v>, &WarpFn<WARP, float32v, float32v, float32v, float32v> };
    }

    // GenT of the final warp classes, they pass their own type: WarpFn is called directly and members are read at fixed offsets
    template<typename WARP, typename... P>
    FS_FORCEINLINE float32v WarpGenT( int32v seed, P... pos ) const
    {
        const WARP& self = static_cast<const WARP&>( *this );
        float32v warpAmp( self.mWarpAmplitude.constant );

        if( self.mWarpAmplitude.simdGeneratorPtr )
        {
            warpAmp = self.GetSourceValue( self.mWarpAmplitude, seed, pos... );

            // Warping by 0 doesn't move the position, skip it if the amplitude is 0 in every lane (e.g. masked regions)
            if( !FS::AnyMask( warpAmp != float32v( 0 ) ) )
            {
                return self.GetSourceValue( self.mSource, seed, pos... );
            }
        }

        float32v warpPos[] = { pos... };
        WarpFn<WARP>( this, warpPos, seed, warpAmp, ( pos * float32v( self.mFrequency ) )... );

        return WarpedSource( self, std::index_sequence_for<P...>(), seed, warpPos );
    }

public:
    float GetWarpFrequency() const { return this->mFrequency; }
    const FastNoise::HybridSource& GetWarpAmplitude() const { return mWarpAmplitude; }
    const FastNoise::GeneratorSource& GetWarpSource() const { return mSource; }

    // One octave of DomainWarpFractal: moves the positions in out by the warp at pos, returns the warp's strength (see WarpFn)
    template<typename... P>
    FS_FORCEINLINE float32v Warp( float32v* out, int32v seed, float32v warpAmp, P... pos ) const
    {
        return std::get<WarpFnPtr<P...>>( mWarpFns )( this, out, seed, warpAmp, pos... );
    }
};

namespace FastNoise
{
    struct WarpGradientLattice
    {
        static constexpr LatticeBlockDims kBlocks = kWarpGradientBlocks;
        static constexpr bool kUsesOffset = false;
        static constexpr bool kSplit4D = true;

        template<typename F>
        FS_FORCEINLINE static F Fade( F t )
        {
            return InterpHermite( t );
        }

        template<typename I>
        FS_FORCEINLINE static I Hash( I seed, I primed )
        {
            return HashPrimesHB( seed ^ primed );
        }

        template<typename I, typename... F>
        FS_FORCEINLINE static auto Corner( I hash, F... )
        {
            return RandomVector( hash, std::index_sequence_for<F...>{} );
        }

        template<typename I, size_t... AXIS>
        FS_FORCEINLINE static auto RandomVector( I hash, std::index_sequence<AXIS...> )
        {
            return std::array{ DecodeAxis<sizeof...( AXIS ), AXIS>( hash )... };
        }

        // The hash is split into one field of bits per axis, from 0 to kMax<D>
        template<int D>
        static constexpr int kShift = ( 32 + D - 1 ) / D;
        template<int D>
        static constexpr int kMax = ( 1 << ( 32 - kShift<D> * ( D - 1 ) ) ) - 1;

        // Not all compilers drop a shift by 0 or the redundant mask of the top field
        template<int D, int AXIS, typename I>
        FS_FORCEINLINE static auto DecodeAxis( I hash )
        {
            if constexpr( AXIS > 0 ) hash = FS::BitShiftRightZeroExtend( hash, kShift<D> * AXIS );
            if constexpr( AXIS < D - 1 ) hash &= I( kMax<D> );
            return FS::Convert<float>( hash );
        }

        // From [0, kMax<D>] to [-1, 1]
        template<typename F, size_t D, size_t... AXIS>
        FS_FORCEINLINE static std::array<F, D> Normalise( const std::array<F, D>& vector, std::index_sequence<AXIS...> )
        {
            return { Fused::FMulSub( vector[AXIS], F( 2.0f / kMax<D> ), F( 1 ) )... };
        }
    };
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainWarpGradient, SIMD> final : public virtual DomainWarpGradient, public DispatchClass<DomainWarp, SIMD>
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
        std::index_sequence_for<P...> axis;
        return WarpGradientLattice::Normalise( GenLattice<WarpGradientLattice>( seed, { pos... }, axis ), axis );
    }
};
