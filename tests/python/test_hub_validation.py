"""Tests for hub config validation.

Tests _validate_irq_pin and _validate_sx1262_pins validators defined in
components/elero/__init__.py.
"""

import pytest
from elero import (
    CONF_BUSY_PIN,
    CONF_GDO0_PIN,
    CONF_IRQ_PIN,
    CONF_PA_POWER,
    CONF_RADIO,
    CONF_RSSI_THRESHOLD,
    CONF_RST_PIN,
    _validate_irq_pin,
    _validate_sx1262_pins,
    _validate_sx1276_pins,
)

from esphome.config_validation import Invalid


class TestIrqPinValidation:
    """Either irq_pin or gdo0_pin must be provided."""

    def test_irq_pin_only_passes(self):
        config = {CONF_IRQ_PIN: {"number": 26}}
        result = _validate_irq_pin(config)
        assert result is config

    def test_gdo0_pin_only_passes(self):
        config = {CONF_GDO0_PIN: {"number": 26}}
        result = _validate_irq_pin(config)
        assert result is config

    def test_both_pins_passes(self):
        config = {CONF_IRQ_PIN: {"number": 26}, CONF_GDO0_PIN: {"number": 27}}
        result = _validate_irq_pin(config)
        assert result is config

    def test_neither_pin_raises(self):
        config = {}
        with pytest.raises(Invalid, match="irq_pin.*gdo0_pin|gdo0_pin.*irq_pin"):
            _validate_irq_pin(config)


class TestSx1262PinValidation:
    """SX1262 radio requires busy_pin and rst_pin."""

    def test_cc1101_no_extra_pins_passes(self):
        config = {CONF_RADIO: "cc1101"}
        result = _validate_sx1262_pins(config)
        assert result is config

    def test_sx1262_with_both_pins_passes(self):
        config = {
            CONF_RADIO: "sx1262",
            CONF_BUSY_PIN: {"number": 36},
            CONF_RST_PIN: {"number": 12},
        }
        result = _validate_sx1262_pins(config)
        assert result is config

    def test_sx1262_missing_busy_raises(self):
        config = {
            CONF_RADIO: "sx1262",
            CONF_RST_PIN: {"number": 12},
        }
        with pytest.raises(Invalid, match="busy_pin"):
            _validate_sx1262_pins(config)

    def test_sx1262_missing_rst_raises(self):
        config = {
            CONF_RADIO: "sx1262",
            CONF_BUSY_PIN: {"number": 36},
        }
        with pytest.raises(Invalid, match="rst_pin"):
            _validate_sx1262_pins(config)

    def test_sx1262_missing_both_raises(self):
        config = {CONF_RADIO: "sx1262"}
        with pytest.raises(Invalid, match="busy_pin"):
            _validate_sx1262_pins(config)

    def test_no_radio_key_passes(self):
        """Config without radio key shouldn't fail (defaults to cc1101)."""
        config = {}
        result = _validate_sx1262_pins(config)
        assert result is config


class TestSx1276Validation:
    """SX1276 radio requires rst_pin, narrows pa_power, and owns rssi_threshold."""

    def test_sx1276_with_rssi_threshold_passes(self):
        config = {
            CONF_RADIO: "sx1276",
            CONF_RST_PIN: {"number": 23},
            CONF_PA_POWER: 17,
            CONF_RSSI_THRESHOLD: -92,
        }
        result = _validate_sx1276_pins(config)
        assert result is config

    def test_sx1276_missing_rst_raises(self):
        config = {CONF_RADIO: "sx1276"}
        with pytest.raises(Invalid, match="rst_pin"):
            _validate_sx1276_pins(config)

    def test_rssi_threshold_on_cc1101_raises(self):
        config = {CONF_RADIO: "cc1101", CONF_RSSI_THRESHOLD: -90}
        with pytest.raises(Invalid, match="rssi_threshold"):
            _validate_sx1276_pins(config)

    def test_rssi_threshold_on_sx1262_raises(self):
        config = {CONF_RADIO: "sx1262", CONF_RSSI_THRESHOLD: -90}
        with pytest.raises(Invalid, match="rssi_threshold"):
            _validate_sx1276_pins(config)
