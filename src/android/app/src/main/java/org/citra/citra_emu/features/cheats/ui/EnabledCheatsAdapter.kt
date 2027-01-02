package org.citra.citra_emu.features.cheats.ui

import android.view.LayoutInflater
import android.view.ViewGroup
import androidx.recyclerview.widget.RecyclerView
import org.citra.citra_emu.databinding.ListItemCheatBinding
import org.citra.citra_emu.features.cheats.model.Cheat

/**
 * [RecyclerView.Adapter] that can display a [Cheat].
 */
class EnabledCheatsAdapter(
    enabledCheats: List<Cheat>
) : RecyclerView.Adapter<EnabledCheatsAdapter.ViewHolder>() {
    private val cheats = enabledCheats.toMutableList()

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): ViewHolder {
        return ViewHolder(
            ListItemCheatBinding.inflate(
                LayoutInflater.from(parent.context),
                parent,
                false
            )
        )
    }

    override fun getItemCount(): Int = cheats.size

    override fun onBindViewHolder(holder: ViewHolder, position: Int) {
        val cheatAtPos = cheats[position]
        with(holder.binding) {
            textName.text = cheatAtPos.getName()
            // use gray text for cheat to indicate edit/delete disabled
            textName.alpha = 0.38f
            cheatSwitch.isChecked = true
            cheatSwitch.setOnCheckedChangeListener { _, _ ->
                // cheat removed from list when toggled off
                cheatAtPos.setEnabled(false)
                val row = holder.bindingAdapterPosition
                if (row != RecyclerView.NO_POSITION) {
                    cheats.removeAt(row)
                    notifyItemRemoved(row)
                }
            }
        }
    }

    class ViewHolder(val binding: ListItemCheatBinding) :
        RecyclerView.ViewHolder(binding.root)

}