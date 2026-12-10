	.section .rdata,"dr"
	.balign 16
	.globl forge_nr_sliders_a_data
	.globl forge_nr_sliders_a_end
forge_nr_sliders_a_data:
	.incbin "assets/dlss5_sliders_a.dlr1"
forge_nr_sliders_a_end:

	.balign 16
	.globl forge_nr_sliders_b_data
	.globl forge_nr_sliders_b_end
forge_nr_sliders_b_data:
	.incbin "assets/dlss5_sliders_b.dlr1"
forge_nr_sliders_b_end:
