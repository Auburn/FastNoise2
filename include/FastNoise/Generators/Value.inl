#include "Value.h"
#include "CubicLattice.inl"

namespace FastNoise
{
    struct ValueLattice
    {
        static constexpr LatticeBlockDims kBlocks = kValueBlocks;
        static constexpr bool kUsesOffset = false;
        static constexpr bool kSplit4D = false;

        template<typename F>
        FS_FORCEINLINE static F Fade( F t )
        {
            return InterpHermite( t );
        }

        template<typename I>
        FS_FORCEINLINE static auto Hash( I seed, I primed )
        {
            return GetValueCoord( seed, primed );
        }

        template<typename F, typename... P>
        FS_FORCEINLINE static F Corner( F value, P... )
        {
            return value;
        }
    };
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Value, SIMD> final : public virtual Value, public DispatchClass<VariableRange<Seeded<ScalableGenerator>>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, P... pos ) const
    {
        seed += int32v( mSeedOffset );
        this->ScalePositions( this, pos... );

        return this->ScaleOutput( this, GenLattice<ValueLattice>( seed, { pos... }, std::index_sequence_for<P...>{} ), -kValueBounds, kValueBounds );
    }
};
