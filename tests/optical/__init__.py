"""Optical anomaly-detection bench harness for the Lightinator test rig.

These tests drive a physical rig: an LED light plus an AS7341 spectral sensor
on the SAME controller inside a dark(ish) cardboard box. They are excluded
from default CI runs and only execute when LIGHTINATOR_RIG_HOST is set.
"""
