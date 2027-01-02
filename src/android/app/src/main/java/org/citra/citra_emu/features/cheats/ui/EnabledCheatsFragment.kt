package org.citra.citra_emu.features.cheats.ui

import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.updatePadding
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.recyclerview.widget.LinearLayoutManager
import com.google.android.material.divider.MaterialDividerItemDecoration
import org.citra.citra_emu.databinding.FragmentEnabledCheatsBinding
import org.citra.citra_emu.features.cheats.model.CheatsViewModel

/**
 * A simplified cheat view fragment that shows enabled cheats only and allows disabling them
 */
class EnabledCheatsFragment : Fragment() {
    private var _binding: FragmentEnabledCheatsBinding? = null
    private val binding get() = _binding!!
    private val cheatsViewModel: CheatsViewModel by activityViewModels()

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentEnabledCheatsBinding.inflate(inflater, container, false)
        return binding.root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)

        binding.enabledCheatList.adapter = EnabledCheatsAdapter(cheatsViewModel.cheats.filter { it.getEnabled() })
        binding.enabledCheatList.layoutManager = LinearLayoutManager(requireContext())
        binding.enabledCheatList.addItemDecoration(
            MaterialDividerItemDecoration(
                requireContext(),
                MaterialDividerItemDecoration.VERTICAL
            )
        )

        binding.toolbarEnabledCheats.setNavigationOnClickListener {
            parentFragmentManager.popBackStack()
        }

        setInsets()
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    // don't render cheat toggles under android navbar in landscape
    private fun setInsets() {
        ViewCompat.setOnApplyWindowInsetsListener(
            binding.root
        ) { _: View, windowInsets: WindowInsetsCompat ->
            val barInsets = windowInsets.getInsets(WindowInsetsCompat.Type.systemBars())
            val cutoutInsets = windowInsets.getInsets(WindowInsetsCompat.Type.displayCutout())

            val leftInsets = barInsets.left + cutoutInsets.left
            val rightInsets = barInsets.right + cutoutInsets.right

            val mlpToolbar =
                binding.toolbarEnabledCheats.layoutParams as ViewGroup.MarginLayoutParams
            mlpToolbar.leftMargin = leftInsets
            mlpToolbar.rightMargin = rightInsets
            binding.toolbarEnabledCheats.layoutParams = mlpToolbar

            binding.enabledCheatList.updatePadding(
                left = leftInsets,
                right = rightInsets,
                bottom = barInsets.bottom
            )
            windowInsets
        }
        // New screen should request insets when window already exists
        ViewCompat.requestApplyInsets(binding.root)
    }
}