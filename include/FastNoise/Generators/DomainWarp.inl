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

        // A random vector, every axis in [-2^31, 2^31]. An axis has a field of hash bits, shifted to the top of a signed integer. The
        // bits below only add a little noise. The low half of the hash repeats every few cells, it is only used mixed with the high half
        template<typename I, typename F>
        FS_FORCEINLINE static auto Corner( I hash, F, F )
        {
            return std::array{ FS::Convert<float>( hash ^ ( hash << 16 ) ), FS::Convert<float>( hash ) };
        }

        template<typename I, typename F>
        FS_FORCEINLINE static auto Corner( I hash, F, F, F )
        {
            hash ^= FS::BitShiftRightZeroExtend( hash, 16 );
            return std::array{ FS::Convert<float>( hash << 22 ), FS::Convert<float>( hash << 11 ), FS::Convert<float>( hash ) };
        }

        template<typename I, typename F>
        FS_FORCEINLINE static auto Corner( I hash, F, F, F, F )
        {
            I square = hash * hash;
            return std::array{ FS::Convert<float>( square ), FS::Convert<float>( square << 8 ), FS::Convert<float>( hash << 8 ), FS::Convert<float>( hash ) };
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
        auto vector = GenLattice<WarpGradientLattice>( seed, { pos... }, std::index_sequence_for<P...>{} );
        for( float32v& v : vector )
        {
            v *= float32v( 1 / kValueBounds );
        }
        return vector;
    }
};
