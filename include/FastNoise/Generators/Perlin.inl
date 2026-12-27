#include "Perlin.h"
#include "Gradient.inl"
#include "CubicLattice.inl"

namespace FastNoise
{
    struct PerlinLattice
    {
        static constexpr LatticeBlockDims kBlocks = kPerlinBlocks;
        static constexpr bool kUsesOffset = true;
        static constexpr bool kSplit4D = true;

        template<typename F>
        FS_FORCEINLINE static F Fade( F t )
        {
            return InterpQuintic( t );
        }

        template<typename I>
        FS_FORCEINLINE static I Hash( I seed, I primed )
        {
            return HashPrimesHB( seed ^ primed );
        }

        template<typename I, typename... F>
        FS_FORCEINLINE static auto Corner( I hash, F... offset )
        {
            return GetGradientDotPerlin( hash, offset... );
        }
    };
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Perlin, SIMD> final : public virtual Perlin, public DispatchClass<VariableRange<Seeded<ScalableGenerator>>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, P... pos ) const
    {
        constexpr int D = sizeof...( P );
        constexpr float kBounding = D == 2 ? 1.726796627044677734375f : D == 3 ? 1.0363423824310302734375f : 1.33858621120452880859375f;

        seed += int32v( mSeedOffset );
        this->ScalePositions( this, pos... );

        return this->ScaleOutput( this, GenLattice<PerlinLattice>( seed, { pos... }, std::index_sequence_for<P...>{} ), -kBounding, kBounding );
    }
};
