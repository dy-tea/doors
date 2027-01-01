#include "macros.h"
#include "spring.h"
#include "str.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static struct wl_list springs;

spring_curve_t *spring_add(const char *name, const double stiffness, const double damping,
		const double mass, const double value_epsilon, const double velocity_epsilon) {
	if (!name || name[0] == '\0')
		return NULL;

	spring_curve_t *existing = spring_find(name);
	if (existing) {
		existing->stiffness = stiffness;
		existing->damping = damping;
		existing->mass = mass;
		existing->value_epsilon = value_epsilon;
		existing->velocity_epsilon = velocity_epsilon;
		wlr_log(WLR_DEBUG, "Updated '%s' (k=%.1f, d=%.1f, m=%.1f)", name, stiffness, damping, mass);
		return existing;
	}

	spring_curve_t *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	snprintf(c->name, sizeof(c->name), "%s", name);
	c->stiffness = stiffness;
	c->damping = damping;
	c->mass = mass;
	c->value_epsilon = value_epsilon;
	c->velocity_epsilon = velocity_epsilon;
	wl_list_insert(&springs, &c->link);
	wlr_log(WLR_DEBUG, "Added '%s' (k=%.1f, d=%.1f, m=%.1f)", name, stiffness, damping, mass);
	return c;
}

bool spring_exists(const char *name) {
	return spring_find(name) != NULL;
}

spring_curve_t *spring_find(const char *name) {
	if (!name || name[0] == '\0')
		return NULL;

	spring_curve_t *c;
	wl_list_for_each(c, &springs, link)
		if (streq(c->name, name))
			return c;

	return NULL;
}

double spring_evaluate(const spring_curve_t *curve, double dt, double *position, double *velocity,
		bool *done) {
	if (!curve || !position || !velocity)
		return position != NULL ? *position : 0.0;

	double v = 0.0;
	const double p = spring_evaluate_at(curve, dt, *position, 1.0, *velocity, &v, done);
	*position = p;
	*velocity = v;
	return p;
}

double spring_evaluate_at(const spring_curve_t *curve, double t, double from, double to,
		double initial_velocity, double *velocity, bool *done) {
	if (!curve)
		return from;
	if (t <= 0.0) {
		if (velocity)
			*velocity = initial_velocity;
		if (done)
			*done = false;
		return from;
	}
	if (curve->mass <= 0.0 || curve->stiffness <= 0.0) {
		if (velocity)
			*velocity = 0.0;
		if (done)
			*done = true;
		return from;
	}

	const double beta = curve->damping / (2.0 * curve->mass);
	const double omega0 = sqrt(curve->stiffness / curve->mass);
	const double x0 = from - to;
	const double v0 = initial_velocity;
	const double envelope = exp(-beta * t);
	const double f32_eps = 1.1920929e-7;
	double p, v;

	if (fabs(beta - omega0) <= f32_eps) {
		// critically damped
		const double c2 = beta * x0 + v0;
		p = to + envelope * (x0 + c2 * t);
		v = envelope * (v0 - c2 * beta * t);
	} else if (beta < omega0) {
		// underdamped
		const double omega1 = sqrt(omega0 * omega0 - beta * beta);
		const double sinTerm = sin(omega1 * t);
		const double cosTerm = cos(omega1 * t);
		const double c2 = (beta * x0 + v0) / omega1;
		p = to + envelope * (x0 * cosTerm + c2 * sinTerm);
		v = envelope * ((-beta * x0 + c2 * omega1) * cosTerm + (-beta * c2 - x0 * omega1) * sinTerm);
	} else {
		// overdamped
		const double omega2 = sqrt(beta * beta - omega0 * omega0);
		const double coshTerm = cosh(omega2 * t);
		const double sinhTerm = sinh(omega2 * t);
		const double c2 = (beta * x0 + v0) / omega2;
		p = to + envelope * (x0 * coshTerm + c2 * sinhTerm);
		v = envelope * ((-beta * x0 + c2 * omega2) * coshTerm + (-beta * c2 + x0 * omega2) * sinhTerm);
	}

	// protect against numerical instability
	if (!isfinite(p) || !isfinite(v)) {
		p = to;
		v = 0.0;
	}
	const double range = fabs(to - from) * 10.0;
	if (range > 0.0) {
		const double lo = (from < to ? from : to) - range;
		const double hi = (from < to ? to : from) + range;
		if (p < lo)
			p = lo;
		else if (p > hi)
			p = hi;
	}

	if (velocity)
		*velocity = v;
	if (done)
		*done = fabs(p - to) < curve->value_epsilon && fabs(v) < curve->velocity_epsilon;

	return p;
}

void spring_init(void) {
	ONCE();
	wl_list_init(&springs);

	spring_add("default", 300.0, 20.0, 1.0, SPRING_EPSILON_DEFAULT, SPRING_EPSILON_DEFAULT);
	spring_add("bouncy", 400.0, 10.0, 1.0, SPRING_EPSILON_DEFAULT, SPRING_EPSILON_DEFAULT);
	spring_add("gentle", 100.0, 15.0, 1.0, SPRING_EPSILON_DEFAULT, SPRING_EPSILON_DEFAULT);
	spring_add("slow", 50.0, 10.0, 2.0, SPRING_EPSILON_DEFAULT, SPRING_EPSILON_DEFAULT);
}

void spring_fini(void) {
	ONCE();
	spring_curve_t *c, *tmp;
	wl_list_for_each_safe(c, tmp, &springs, link) {
		wl_list_remove(&c->link);
		free(c);
	}
}
