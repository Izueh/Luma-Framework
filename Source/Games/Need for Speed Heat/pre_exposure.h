#pragma once

#include <cmath>

// The product of the TAA's exposure ratios since SR's history last restarted: Heat's scene color is pre-exposed, and SR only needs the
// exposure relative to its own history
class PreExposure
{
public:
   // Once per SR draw
   float Update(float exposure_ratio, bool sr_history_resets)
   {
      if (sr_history_resets)
         product = 1.f;
      else
         product *= exposure_ratio;
      if (!std::isfinite(product) || product <= 0.f)
         product = 1.f;
      return product;
   }

   // For the Info tab
   float Get() const
   {
      return product;
   }

private:
   float product = 1.f;
};
