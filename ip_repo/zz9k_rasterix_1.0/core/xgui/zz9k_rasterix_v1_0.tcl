# Definitional proc to organize widgets for parameters.
proc init_gui { IPINST } {
  ipgui::add_param $IPINST -name "Component_Name"
  #Adding Page
  set Page_0 [ipgui::add_page $IPINST -name "Page 0"]
  ipgui::add_param $IPINST -name "C_S_AXI_ADDR_WIDTH" -parent ${Page_0}
  ipgui::add_param $IPINST -name "C_S_AXI_DATA_WIDTH" -parent ${Page_0}
  ipgui::add_param $IPINST -name "TMU_COUNT" -parent ${Page_0}
  ipgui::add_param $IPINST -name "ENABLE_STENCIL" -parent ${Page_0}

}

proc update_PARAM_VALUE.C_S_AXI_ADDR_WIDTH { PARAM_VALUE.C_S_AXI_ADDR_WIDTH } {
	# Procedure called to update C_S_AXI_ADDR_WIDTH when any of the dependent parameters in the arguments change
}

proc validate_PARAM_VALUE.C_S_AXI_ADDR_WIDTH { PARAM_VALUE.C_S_AXI_ADDR_WIDTH } {
	# Procedure called to validate C_S_AXI_ADDR_WIDTH
	return true
}

proc update_PARAM_VALUE.C_S_AXI_DATA_WIDTH { PARAM_VALUE.C_S_AXI_DATA_WIDTH } {
	# Procedure called to update C_S_AXI_DATA_WIDTH when any of the dependent parameters in the arguments change
}

proc validate_PARAM_VALUE.C_S_AXI_DATA_WIDTH { PARAM_VALUE.C_S_AXI_DATA_WIDTH } {
	# Procedure called to validate C_S_AXI_DATA_WIDTH
	return true
}
proc update_PARAM_VALUE.TMU_COUNT { PARAM_VALUE.TMU_COUNT } {
}

proc validate_PARAM_VALUE.TMU_COUNT { PARAM_VALUE.TMU_COUNT } {
    set value [get_property value ${PARAM_VALUE.TMU_COUNT}]
    return [expr {$value == 1 || $value == 2}]
}
proc validate_PARAM_VALUE.ENABLE_STENCIL { PARAM_VALUE.ENABLE_STENCIL } {
    set value [get_property value ${PARAM_VALUE.ENABLE_STENCIL}]
    return [expr {$value == 0 || $value == 1}]
}

proc update_MODELPARAM_VALUE.C_S_AXI_ADDR_WIDTH { MODELPARAM_VALUE.C_S_AXI_ADDR_WIDTH PARAM_VALUE.C_S_AXI_ADDR_WIDTH } {
	# Procedure called to set VHDL generic/Verilog parameter value(s) based on TCL parameter value
	set_property value [get_property value ${PARAM_VALUE.C_S_AXI_ADDR_WIDTH}] ${MODELPARAM_VALUE.C_S_AXI_ADDR_WIDTH}
}

proc update_MODELPARAM_VALUE.C_S_AXI_DATA_WIDTH { MODELPARAM_VALUE.C_S_AXI_DATA_WIDTH PARAM_VALUE.C_S_AXI_DATA_WIDTH } {
	# Procedure called to set VHDL generic/Verilog parameter value(s) based on TCL parameter value
	set_property value [get_property value ${PARAM_VALUE.C_S_AXI_DATA_WIDTH}] ${MODELPARAM_VALUE.C_S_AXI_DATA_WIDTH}
}

proc update_MODELPARAM_VALUE.TMU_COUNT { MODELPARAM_VALUE.TMU_COUNT PARAM_VALUE.TMU_COUNT } {
    set_property value [get_property value ${PARAM_VALUE.TMU_COUNT}] ${MODELPARAM_VALUE.TMU_COUNT}
}

proc update_MODELPARAM_VALUE.ENABLE_STENCIL { MODELPARAM_VALUE.ENABLE_STENCIL PARAM_VALUE.ENABLE_STENCIL } {
    set_property value [get_property value ${PARAM_VALUE.ENABLE_STENCIL}] ${MODELPARAM_VALUE.ENABLE_STENCIL}
}

